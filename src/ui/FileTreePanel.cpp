#include "ui/FileTreePanel.h"

#include "ssh/SftpModel.h"
#include "ssh/SftpWorker.h"

#include <QApplication>
#include <QClipboard>
#include <QDebug>
#include <QDesktopServices>
#include <QDir>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QStandardPaths>
#include <QToolBar>
#include <QTreeView>
#include <QUrl>
#include <QVBoxLayout>

namespace termdock {

namespace {

QString formatBytes(qint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    const double kb = bytes / 1024.0;
    if (kb < 1024.0)
        return QStringLiteral("%1 KB").arg(kb, 0, 'f', 1);
    const double mb = kb / 1024.0;
    if (mb < 1024.0)
        return QStringLiteral("%1 MB").arg(mb, 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(mb / 1024.0, 0, 'f', 2);
}

QString formatDuration(qint64 seconds)
{
    if (seconds < 1)
        return QStringLiteral("不到 1 秒");
    if (seconds < 60)
        return QStringLiteral("%1 秒").arg(seconds);
    if (seconds < 3600)
        return QStringLiteral("%1 分 %2 秒").arg(seconds / 60).arg(seconds % 60);
    return QStringLiteral("%1 小时 %2 分").arg(seconds / 3600).arg((seconds % 3600) / 60);
}

} // namespace

FileTreePanel::FileTreePanel(QWidget *parent)
    : QWidget(parent)
{
    setupUi();
}

void FileTreePanel::setupUi()
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    m_toolbar = new QToolBar(this);
    m_toolbar->setIconSize(QSize(15, 15));
    m_toolbar->setToolButtonStyle(Qt::ToolButtonTextOnly);
    m_toolbar->addAction(QStringLiteral("上级"), this, &FileTreePanel::goUpOneLevel);
    m_toolbar->addAction(QStringLiteral("重连"), this, [this]() {
        setStatus(QStringLiteral("正在重连 SFTP…"));
        emit retryRequested();
    });
    m_toolbar->addAction(QStringLiteral("刷新"), this, &FileTreePanel::refreshCurrent);
    m_toolbar->addAction(QStringLiteral("上传"), this, &FileTreePanel::uploadFiles);
    m_cancelDownloadAction = m_toolbar->addAction(QStringLiteral("取消下载"), this,
                                                  &FileTreePanel::cancelDownloads);
    m_cancelDownloadAction->setEnabled(false);
    m_cancelDownloadAction->setToolTip(QStringLiteral("停止当前批量下载：正在传的文件会被中断，半截文件会删掉"));

    // 路径栏可以直接改：回车跳到 ~ / 绝对路径 / 相对当前目录（比如打 /mnt 回车）
    m_pathEdit = new QLineEdit(this);
    m_pathEdit->setObjectName(QStringLiteral("pathEdit"));
    m_pathEdit->setFrame(false);
    m_pathEdit->setReadOnly(true);
    m_pathEdit->setText(QStringLiteral("未连接"));
    m_pathEdit->setToolTip(QStringLiteral("点一下就能改路径，回车跳转（支持 ~、/mnt 这种绝对路径、"
                                          "以及相对当前目录的名字）"));
    layout->addWidget(m_toolbar);
    layout->addWidget(m_pathEdit);

    m_view = new QTreeView(this);
    m_view->setUniformRowHeights(true);
    m_view->setAnimated(false);
    // 双击展开由 openSelection() 自己处理：视图默认也会在双击时展开，
    // 两个动作叠加的结果是展开后立刻被收回去（双击永远打不开文件夹）
    m_view->setExpandsOnDoubleClick(false);
    m_view->setAlternatingRowColors(false);
    // Ctrl/Shift 多选：批量下载、批量删除都靠它
    m_view->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_view->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    // 表头：可点击排序、可拖动列宽；双击分隔线按内容自适应是 Qt 内建行为
    m_view->header()->setStretchLastSection(false);
    m_view->header()->setSectionsClickable(true);
    m_view->header()->setSortIndicatorShown(true);
    m_view->header()->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_view->header(), &QHeaderView::sectionClicked, this, [this](int section) {
        if (!m_model)
            return;
        // 点当前排序列就翻转方向，点别的列就从升序开始
        Qt::SortOrder order = Qt::AscendingOrder;
        if (section == m_model->sortColumn()) {
            order = m_model->sortOrder() == Qt::AscendingOrder ? Qt::DescendingOrder
                                                               : Qt::AscendingOrder;
        }
        m_model->setSort(section, order);
        m_view->header()->setSortIndicator(section, order);
    });
    connect(m_view->header(), &QWidget::customContextMenuRequested, this,
            &FileTreePanel::showHeaderMenu);
    // 拖拽上传：把本地文件/文件夹拖到树里（文件夹行 → 该文件夹，其他位置 → 当前目录）
    m_view->viewport()->setAcceptDrops(true);
    m_view->viewport()->installEventFilter(this);
    layout->addWidget(m_view, 1);

    m_status = new QLabel(this);
    m_status->setObjectName(QStringLiteral("hint"));
    m_status->setContentsMargins(10, 4, 10, 6);
    m_status->setText(QStringLiteral("未连接"));
    layout->addWidget(m_status);

    // 平时只读展示当前目录，点进去就能改；回车跳转
    connect(m_pathEdit, &QLineEdit::returnPressed, this, &FileTreePanel::commitPathEdit);
    connect(m_pathEdit, &QLineEdit::editingFinished, this, [this]() {
        // 回车已经处理过；这里只负责“改了一半又点别处”时把显示还原
        updatePathLabel();
    });
    connect(m_view, &QTreeView::doubleClicked, this, &FileTreePanel::openSelection);
    // 每展开一层就探一下这层的子目录内容：这样空目录不会白带一个展开箭头
    connect(m_view, &QTreeView::expanded, this, [this](const QModelIndex &index) {
        if (m_model)
            m_model->probeChildren(index);
    });
    connect(m_view, &QWidget::customContextMenuRequested, this, &FileTreePanel::showContextMenu);
    // 选择模型要等 setModel 之后才存在，相关信号在 attach() 里连接

    m_refreshTimer.setSingleShot(true);
    m_refreshTimer.setInterval(200);
    connect(&m_refreshTimer, &QTimer::timeout, this, &FileTreePanel::flushRefresh);

    updatePathLabel();
}

void FileTreePanel::attach(SftpModel *model, SftpWorker *worker)
{
    detach();
    m_model = model;
    m_worker = worker;
    m_view->setModel(model);
    if (model) {
        // 不能用 Qt::UniqueConnection（lambda 不支持），重复连也只是多删一次哈希表
        connect(model, &QObject::destroyed, this,
                [this, model]() { m_expandedByModel.remove(model); });
        // 必须在设置 model 之后再配列宽，否则 Qt 会因为 section 数为 0 而崩溃
        const bool restoreHeader = !m_headerState.isEmpty();
        if (restoreHeader)
            m_view->header()->restoreState(m_headerState); // 切回标签时别把用户拖好的列宽清掉
        else
            applyHeaderDefaults();
        m_view->header()->setSortIndicator(m_model->sortColumn(), m_model->sortOrder());
        // 目录列完后按内容自适应一次列宽；之后用户拖过就不该再被程序改回去
        m_autoColumnWidths = !restoreHeader;
        m_attached.append(connect(model, &QAbstractItemModel::rowsInserted, this,
                                  [this](const QModelIndex &, int, int) {
                                      if (!m_autoColumnWidths)
                                          return;
                                      m_autoColumnWidths = false;
                                      applyAutoColumnWidths();
                                  }));
        if (QItemSelectionModel *selection = m_view->selectionModel()) {
            m_attached.append(connect(selection, &QItemSelectionModel::currentChanged, this,
                                      [this](const QModelIndex &, const QModelIndex &) {
                                          updatePathLabel();
                                      }));
        }
    }
    if (model) {
        // 恢复这个模型上次的展开状态（切换标签不该把树缩回去）
        const QStringList saved = m_expandedByModel.value(model);
        if (qEnvironmentVariableIsSet("TERMDOCK_DEBUG_TREE")) {
            qWarning("attach: 恢复 model=%p 展开 %d 个：%s", static_cast<void *>(model),
                     int(saved.size()), qPrintable(saved.join(QLatin1Char(','))));
        }
        for (const QString &path : saved) {
            const QModelIndex index = model->indexForPath(path);
            if (index.isValid())
                m_view->expand(index);
        }
    }
    if (model && worker) {
        m_attached.append(connect(worker, &SftpWorker::progressed, this,
                                  [this](quint64 id, qint64 done, qint64 total, double speed) {
                                      // 批量下载按 id 聚合成总进度；双击预览这类单文件传输照旧直显
                                      const auto item = m_downloads.find(id);
                                      if (item != m_downloads.end()) {
                                          item->done = done;
                                          if (total > 0)
                                              item->total = total;
                                          m_lastSpeed = speed;
                                          updateTransferStatus();
                                          return;
                                      }
                                      QString text = QStringLiteral("传输中 %1").arg(formatBytes(done));
                                      if (total > 0)
                                          text += QStringLiteral(" / %1（%2%）")
                                                      .arg(formatBytes(total))
                                                      .arg(int(done * 100 / total));
                                      if (speed >= 1.0)
                                          text += QStringLiteral(" · %1/s").arg(formatBytes(qint64(speed)));
                                      if (total > done && speed >= 1.0)
                                          text += QStringLiteral(" · 剩余 %1")
                                                      .arg(formatDuration(qint64((total - done) / speed)));
                                      setStatus(text);
                                  }));
        m_attached.append(connect(worker, &SftpWorker::succeeded, this,
                                  [this](quint64 id, const QString &message) {
                                      const auto item = m_downloads.find(id);
                                      if (item != m_downloads.end()) {
                                          item->finished = true;
                                          item->ok = true;
                                          if (item->total > 0)
                                              item->done = item->total;
                                          updateTransferStatus();
                                          return;
                                      }
                                      setStatus(message);
                                      const QString localPath = m_openAfterDownload.take(id);
                                      if (!localPath.isEmpty())
                                          QDesktopServices::openUrl(QUrl::fromLocalFile(localPath));
                                      // 结构变化后自动刷新受影响目录，省得用户手动点刷新。
                                      // 必须刷父目录：被改名/删除的条目自己已经不在服务器上了，去列它会报 SFTP 错误。
                                      const QString dirPath = m_refreshDirs.take(id);
                                      if (!dirPath.isEmpty())
                                          refreshDirPath(dirPath);
                                  }));
        m_attached.append(connect(worker, &SftpWorker::failedOp, this,
                                  [this](quint64 id, const QString &message) {
                                      auto item = m_downloads.find(id);
                                      if (item != m_downloads.end()) {
                                          item->finished = true;
                                          item->ok = false;
                                          m_lastTransferError = message;
                                          updateTransferStatus();
                                          return;
                                      }
                                      setStatus(message);
                                  }));
        m_attached.append(connect(worker, &SftpWorker::cancelled, this,
                                  [this](quint64 id, const QString &message) {
                                      auto item = m_downloads.find(id);
                                      if (item == m_downloads.end()) {
                                          setStatus(message);
                                          return;
                                      }
                                      item->finished = true;
                                      item->cancelled = true;
                                      updateTransferStatus();
                                  }));
        setStatus(QStringLiteral("正在加载目录…"));
    }
    updatePathLabel();
}

void FileTreePanel::detach()
{
    // 摘掉面板前先把展开状态存进模型自己的记录里：这样切标签、开关标签回来，
    // 展开过的目录还是展开的（openSession 会先 detach 再 attach，所以必须在这存）
    if (m_model) {
        const QStringList expanded = expandedPaths();
        if (qEnvironmentVariableIsSet("TERMDOCK_DEBUG_TREE")) {
            qWarning("detach: model=%p 展开 %d 个：%s", static_cast<void *>(m_model),
                     int(expanded.size()), qPrintable(expanded.join(QLatin1Char(','))));
        }
        m_expandedByModel.insert(m_model, expanded);
    }
    // 每次切标签都会重新 attach，旧连接必须断开：否则信号会一直累积，
    // 上一个会话的操作结果会写到当前面板的状态栏里
    for (const QMetaObject::Connection &connection : m_attached)
        disconnect(connection);
    m_attached.clear();
    // 只有真正挂过 model 才存：attach() 一进来就会先 detach()，那时空表头的
    // 默认状态（7 列各 100px）会被当成“用户设置”存下来，默认列宽预设就永远失效
    if (m_model && m_view->header())
        m_headerState = m_view->header()->saveState(); // 列宽/显隐跟着面板走，切标签不丢
    m_view->setModel(nullptr);
    m_model = nullptr;
    m_worker = nullptr;
    m_openAfterDownload.clear();
    m_refreshDirs.clear();
    m_pendingRefreshPaths.clear();
    m_refreshTimer.stop();
    // 切标签时旧 worker 还在传的话，别让新面板以为有下载在跑
    m_downloads.clear();
    m_lastSpeed = 0.0;
    m_lastTransferError.clear();
    if (m_cancelDownloadAction)
        m_cancelDownloadAction->setEnabled(false);
    setStatus(QStringLiteral("未连接"));
    m_status->setToolTip(QString());
    updatePathLabel();
}

void FileTreePanel::setStatus(const QString &message)
{
    m_status->setText(message);
}

QModelIndex FileTreePanel::selectedIndex() const
{
    return m_view->currentIndex();
}

QModelIndexList FileTreePanel::selectedRows() const
{
    if (!m_model || !m_view->selectionModel())
        return QModelIndexList();
    const QModelIndexList rows = m_view->selectionModel()->selectedRows(SftpModel::NameColumn);
    if (rows.size() <= 1)
        return rows;
    // 同时选中父目录和它里面的文件时只保留父目录：否则删除会先删掉父项、再对已不存在的子项报错，
    // 下载也会把同一份内容传两遍
    QSet<QString> selected;
    for (const QModelIndex &row : rows)
        selected.insert(m_model->pathForIndex(row));
    QModelIndexList unique;
    for (const QModelIndex &row : rows) {
        QString parent = remotepath::parent(m_model->pathForIndex(row));
        bool nested = false;
        while (!parent.isEmpty() && parent != QLatin1String("/") && parent != QLatin1String(".")) {
            if (selected.contains(parent)) {
                nested = true;
                break;
            }
            parent = remotepath::parent(parent);
        }
        if (!nested)
            unique.append(row);
    }
    return unique;
}

QModelIndex FileTreePanel::currentDirectoryIndex() const
{
    if (!m_model)
        return QModelIndex();
    const QModelIndex current = selectedIndex();
    if (!current.isValid())
        return QModelIndex();
    if (m_model->isDirIndex(current))
        return current;
    return current.parent();
}

QString FileTreePanel::currentDirectory() const
{
    if (!m_model)
        return QString();
    const QModelIndex current = selectedIndex();
    if (!current.isValid())
        return m_model->homePath();
    const QString path = m_model->pathForIndex(current);
    if (m_model->isDirIndex(current))
        return path;
    return remotepath::parent(path);
}

void FileTreePanel::updatePathLabel()
{
    if (!m_pathEdit)
        return;
    if (!m_model) {
        m_pathEdit->setText(QStringLiteral("未连接"));
        m_pathEdit->setReadOnly(true);
        return;
    }
    // 正在输入时不要抢用户的字
    if (m_pathEdit->hasFocus())
        return;
    const QString dir = currentDirectory();
    const QString shown = dir.isEmpty() ? m_model->homePath() : dir;
    m_pathEdit->setText(shown);
    m_pathEdit->setCursorPosition(shown.size());
    m_pathEdit->setReadOnly(false);
}

// 采集当前展开的目录路径（只递归已展开的节点，够用且省事）
void FileTreePanel::collectExpanded(const QModelIndex &parent, QStringList *out) const
{
    if (!m_model || !out)
        return;
    const int rows = m_model->rowCount(parent);
    for (int row = 0; row < rows; ++row) {
        const QModelIndex index = m_model->index(row, 0, parent);
        if (!index.isValid() || !m_view->isExpanded(index))
            continue;
        out->append(m_model->pathForIndex(index));
        collectExpanded(index, out);
    }
}

QStringList FileTreePanel::expandedPaths() const
{
    QStringList out;
    if (m_model)
        collectExpanded(QModelIndex(), &out);
    return out;
}

void FileTreePanel::commitPathEdit()
{
    if (!m_model) {
        updatePathLabel();
        return;
    }
    navigateTo(m_pathEdit->text());
}

// 回车跳转：~ 是登录后的家目录，/ 开头是绝对路径，其余按“相对当前目录”处理
void FileTreePanel::navigateTo(const QString &target)
{
    if (!m_model)
        return;
    QString input = target.trimmed();
    const QString root = m_model->homePath();
    if (input.isEmpty() || root.isEmpty()) {
        updatePathLabel();
        return;
    }

    QString resolved;
    if (input == QLatin1String("~")) {
        resolved = m_model->loginHome();
    } else if (input.startsWith(QLatin1String("~/"))) {
        resolved = m_model->loginHome() + input.mid(1);
    } else if (input.startsWith(QLatin1Char('~'))) {
        // ~别人的家目录：SFTP 解不开，别拼出一个假的相对路径让人以为跳错了
        setStatus(QStringLiteral("只支持 ~（自己的家目录），~用户名 这类路径请直接写绝对路径"));
        updatePathLabel();
        return;
    } else if (input.startsWith(QLatin1Char('/'))) {
        resolved = input;
    } else {
        resolved = root + QLatin1Char('/') + input;
    }
    // 远端是 POSIX 路径：QDir::cleanPath 在 Windows 上会把 '\' 当分隔符，
    // 把 Linux 合法文件名 a\b.txt 拆成目录 a 和文件 b.txt
    resolved = remotepath::normalize(resolved);
    if (resolved.isEmpty()) {
        updatePathLabel();
        return;
    }
    if (resolved == root) {
        m_pathEdit->setText(root);
        m_pathEdit->clearFocus();
        return;
    }

    // 换了根目录，旧根下的展开状态就没意义了
    m_expandedByModel.remove(m_model);
    m_model->setHomePath(resolved);
    setStatus(QStringLiteral("正在打开 %1 …").arg(resolved));
    m_pathEdit->setText(resolved);
    m_pathEdit->setCursorPosition(resolved.size());
    m_pathEdit->setReadOnly(false);
    m_view->setFocus(Qt::OtherFocusReason);
}

void FileTreePanel::goUpOneLevel()
{
    if (!m_model)
        return;
    const QString root = m_model->homePath();
    if (root.isEmpty() || root == QLatin1String("/"))
        return;
    const QString parent = remotepath::parent(root);
    if (parent.isEmpty() || parent == root)
        return;
    navigateTo(parent);
}

quint64 FileTreePanel::enqueueStructural(SftpWorker::Op op, const QString &path, const QString &path2)
{
    const quint64 id = m_worker->enqueue(op, path, path2);
    // 结构变化发生在远端目标所在的目录里，操作完成后刷那个目录。
    // 上传时 path 是本地文件、path2 才是远端目标。
    const QString &remotePath = (op == SftpWorker::Op::Upload) ? path2 : path;
    m_refreshDirs.insert(id, remotepath::parent(remotePath));
    return id;
}

void FileTreePanel::refreshDirPath(const QString &path)
{
    if (!m_model || path.isEmpty())
        return;
    // 拖拽/批量操作会连着触发很多次，合并成一次刷新
    m_pendingRefreshPaths.insert(path);
    if (!m_refreshTimer.isActive())
        m_refreshTimer.start();
}

void FileTreePanel::flushRefresh()
{
    const QSet<QString> paths = m_pendingRefreshPaths;
    m_pendingRefreshPaths.clear();
    if (!m_model)
        return;
    for (const QString &path : paths) {
        const QModelIndex index = m_model->indexForPath(path);
        if (index.isValid())
            m_model->refresh(index);
        else if (path == m_model->homePath())
            m_model->refresh(QModelIndex()); // 根目录本身没有 QModelIndex
    }
}

QString FileTreePanel::dropTargetDir(const QPoint &pos) const
{
    if (!m_model)
        return QString();
    const QModelIndex index = m_view->indexAt(pos);
    if (!index.isValid())
        return currentDirectory();
    const QString path = m_model->pathForIndex(index);
    if (m_model->isDirIndex(index))
        return path; // 落在文件夹上就传进这个文件夹
    return remotepath::parent(path);
}

void FileTreePanel::uploadLocalPath(const QString &local, const QString &remoteDir)
{
    const QFileInfo info(local);
    const QString remote = remoteDir + QLatin1Char('/') + info.fileName();
    if (!info.isDir()) {
        enqueueStructural(SftpWorker::Op::Upload, info.absoluteFilePath(), remote);
        return;
    }
    // 文件夹：先建远端目录，再把里面的东西排到队尾（worker 单线程 FIFO，顺序有保证）
    enqueueStructural(SftpWorker::Op::Mkdir, remote);
    const QFileInfoList children =
        QDir(local).entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    for (const QFileInfo &child : children)
        uploadLocalPath(child.absoluteFilePath(), remote);
}

bool FileTreePanel::eventFilter(QObject *watched, QEvent *event)
{
    if (watched != m_view->viewport())
        return QWidget::eventFilter(watched, event);

    switch (event->type()) {
    case QEvent::DragEnter:
    case QEvent::DragMove: {
        auto *dragEvent = static_cast<QDragMoveEvent *>(event);
        const QString target = dropTargetDir(dragEvent->position().toPoint());
        bool hasLocalFile = false;
        for (const QUrl &url : dragEvent->mimeData()->urls()) {
            if (url.isLocalFile() && QFileInfo::exists(url.toLocalFile())) {
                hasLocalFile = true;
                break;
            }
        }
        if (!m_model || !m_worker || target.isEmpty() || !hasLocalFile) {
            dragEvent->ignore();
            return true;
        }
        if (event->type() == QEvent::DragEnter)
            m_statusBeforeDrag = m_status->text();
        setStatus(QStringLiteral("松开即可上传到 %1").arg(target));
        dragEvent->setDropAction(Qt::CopyAction);
        dragEvent->accept();
        return true;
    }
    case QEvent::DragLeave:
        if (!m_statusBeforeDrag.isEmpty())
            setStatus(m_statusBeforeDrag);
        m_statusBeforeDrag.clear();
        return true;
    case QEvent::Drop: {
        auto *dropEvent = static_cast<QDropEvent *>(event);
        const QString target = dropTargetDir(dropEvent->position().toPoint());
        if (!m_model || !m_worker || target.isEmpty()) {
            dropEvent->ignore();
            return true;
        }
        int count = 0;
        for (const QUrl &url : dropEvent->mimeData()->urls()) {
            if (!url.isLocalFile())
                continue;
            const QString local = url.toLocalFile();
            if (!QFileInfo::exists(local))
                continue;
            uploadLocalPath(local, target);
            ++count;
        }
        if (count == 0) {
            setStatus(QStringLiteral("拖进来的内容里没有可上传的本地文件"));
            dropEvent->ignore();
            return true;
        }
        setStatus(QStringLiteral("正在上传 %1 项到 %2 …").arg(count).arg(target));
        dropEvent->setDropAction(Qt::CopyAction);
        dropEvent->accept();
        return true;
    }
    default:
        break;
    }
    return QWidget::eventFilter(watched, event);
}

void FileTreePanel::refreshCurrent()
{
    if (!m_model)
        return;
    const QModelIndex dir = currentDirectoryIndex();
    if (dir.isValid())
        m_model->refresh(dir);
    else
        m_model->refresh(QModelIndex());
    setStatus(QStringLiteral("正在刷新…"));
}

void FileTreePanel::makeDirectory()
{
    if (!m_model || !m_worker)
        return;
    const QString base = currentDirectory();
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("新建文件夹"),
                                               QStringLiteral("名称："), QLineEdit::Normal,
                                               QString(), &ok);
    if (!ok || name.trimmed().isEmpty())
        return;
    enqueueStructural(SftpWorker::Op::Mkdir, base + QLatin1Char('/') + name.trimmed());
    setStatus(QStringLiteral("正在创建文件夹 %1 …").arg(name.trimmed()));
}

void FileTreePanel::makeFile()
{
    if (!m_model || !m_worker)
        return;
    const QString base = currentDirectory();
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("新建文件"),
                                               QStringLiteral("文件名（例如 notes.txt）："),
                                               QLineEdit::Normal, QString(), &ok);
    if (!ok || name.trimmed().isEmpty())
        return;
    enqueueStructural(SftpWorker::Op::CreateFile, base + QLatin1Char('/') + name.trimmed());
    setStatus(QStringLiteral("正在创建文件 %1 …").arg(name.trimmed()));
}

void FileTreePanel::uploadFiles()
{
    if (!m_model || !m_worker)
        return;
    const QString base = currentDirectory();
    const QStringList files = QFileDialog::getOpenFileNames(this, QStringLiteral("上传到 %1").arg(base));
    for (const QString &local : files) {
        const QString remote = base + QLatin1Char('/') + QFileInfo(local).fileName();
        enqueueStructural(SftpWorker::Op::Upload, local, remote);
    }
    if (!files.isEmpty())
        setStatus(QStringLiteral("已加入 %1 个上传任务").arg(files.size()));
}

void FileTreePanel::applyHeaderDefaults()
{
    QHeaderView *header = m_view->header();
    // 全部 Interactive：列宽交给用户拖；双击分隔线按内容自适应是 Qt 内建行为
    header->setMinimumSectionSize(56);
    const int widths[SftpModel::ColumnCount] = {156, 70, 68, 120, 92, 64, 64};
    for (int column = 0; column < SftpModel::ColumnCount; ++column) {
        header->setSectionResizeMode(column, QHeaderView::Interactive);
        header->resizeSection(column, widths[column]);
    }
    // 面板默认只有 380px：默认露出 名称/大小/修改时间，其余在表头右键里勾出来
    header->setSectionHidden(SftpModel::TypeColumn, true);
    header->setSectionHidden(SftpModel::ModeColumn, true);
    header->setSectionHidden(SftpModel::OwnerColumn, true);
    header->setSectionHidden(SftpModel::GroupColumn, true);
    header->setSortIndicator(m_model->sortColumn(), m_model->sortOrder());
}

void FileTreePanel::applyAutoColumnWidths()
{
    QHeaderView *header = m_view->header();
    header->resizeSections(QHeaderView::ResizeToContents);
    // 名称列吃掉剩余宽度，上限 360：面板拉宽时别让文件名把别的列顶到看不见
    int others = 0;
    for (int column = 0; column < SftpModel::ColumnCount; ++column) {
        if (column == SftpModel::NameColumn || header->isSectionHidden(column))
            continue;
        others += header->sectionSize(column);
    }
    const int remaining = m_view->viewport()->width() - others - 8;
    header->resizeSection(SftpModel::NameColumn,
                          qBound(header->minimumSectionSize(), remaining, 360));
}

void FileTreePanel::downloadSelection()
{
    if (!m_model || !m_worker)
        return;
    const QModelIndexList rows = selectedRows();
    if (rows.isEmpty())
        return;

    // 多选时只问一次落地目录，所有选中项平铺进去（和 MobaXterm / WinSCP 一样）
    const bool anyDir = rows.size() > 1 || m_model->isDirIndex(rows.first());
    const QString dir = QFileDialog::getExistingDirectory(
        this, anyDir ? QStringLiteral("下载到本地目录") : QStringLiteral("下载到本地目录"),
        QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
    if (dir.isEmpty())
        return;

    // 覆盖检查也汇总成一次：别让用户为 10 个文件点 10 次弹框
    QStringList conflicts;
    for (const QModelIndex &row : rows) {
        const QString name = m_model->nameForIndex(row);
        if (QFileInfo::exists(dir + QLatin1Char('/') + name))
            conflicts.append(name);
    }
    if (!conflicts.isEmpty()) {
        const QString detail = conflicts.size() == 1
            ? QStringLiteral("本地已有同名文件/文件夹 %1，继续会覆盖其中同名内容。\n确定继续吗？")
                  .arg(conflicts.first())
            : QStringLiteral("本地已有 %1 个同名文件/文件夹：\n%2\n\n继续会覆盖其中同名内容，确定继续吗？")
                  .arg(conflicts.size()).arg(conflicts.join(QLatin1Char('\n')));
        if (QMessageBox::question(this, QStringLiteral("已存在同名项"), detail,
                                  QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel)
            != QMessageBox::Yes)
            return;
    }

    // 明确“下载到…”的请求只落地，不自动打开：以前这里也登记到 m_openAfterDownload，
    // 结果下载完就被 XDG 默认程序“打开”，系统弹“出于安全考虑不可执行此文件”
    for (const QModelIndex &row : rows) {
        const SftpEntry entry = m_model->entryForIndex(row);
        const QString local = dir + QLatin1Char('/') + entry.name;
        const quint64 id = m_worker->enqueue(SftpWorker::Op::Download, entry.path, local);
        DownloadItem item;
        item.name = entry.name;
        item.total = entry.isDir ? 0 : entry.size; // 目录大小未知，进度里按项数算
        m_downloads.insert(id, item);
    }
    m_downloadTarget = dir;
    m_lastTransferError.clear();
    if (m_cancelDownloadAction)
        m_cancelDownloadAction->setEnabled(true);
    updateTransferStatus();
}

void FileTreePanel::updateTransferStatus()
{
    if (!m_cancelDownloadAction)
        return;
    if (m_downloads.isEmpty()) {
        m_cancelDownloadAction->setEnabled(false);
        return;
    }

    int finished = 0;
    int failed = 0;
    int cancelled = 0;
    qint64 done = 0;
    qint64 total = 0;
    bool unknownTotal = false;
    for (const DownloadItem &item : m_downloads) {
        if (item.finished) {
            ++finished;
            if (item.cancelled)
                ++cancelled;
            else if (!item.ok)
                ++failed;
        }
        if (item.total > 0)
            total += item.total;
        else
            unknownTotal = true;
        done += item.done;
    }

    const int count = int(m_downloads.size());
    if (finished >= count) {
        const QString target = m_downloadTarget;
        m_downloads.clear();
        m_cancelDownloadAction->setEnabled(false);
        QString text = QStringLiteral("已下载 %1 项到 %2").arg(count).arg(target);
        if (failed > 0)
            text += QStringLiteral("，%1 项失败").arg(failed);
        if (cancelled > 0)
            text += QStringLiteral("，%1 项已取消").arg(cancelled);
        if (failed > 0 && !m_lastTransferError.isEmpty())
            text += QStringLiteral("（%1）").arg(m_lastTransferError);
        setStatus(text);
        m_status->setToolTip(failed > 0 ? m_lastTransferError : QString());
        return;
    }

    QString text = QStringLiteral("下载中：已完成 %1/%2 项").arg(finished).arg(count);
    if (unknownTotal) {
        // 目录没列之前不知道总大小，只报已传输量，不编一个百分比出来
        text += QStringLiteral(" · 已传输 %1").arg(formatBytes(done));
    } else if (total > 0) {
        text += QStringLiteral(" · 总体 %1 / %2（%3%）")
                    .arg(formatBytes(done), formatBytes(total))
                    .arg(int(done * 100 / total));
    }
    if (m_lastSpeed >= 1.0)
        text += QStringLiteral(" · %1/s").arg(formatBytes(qint64(m_lastSpeed)));
    setStatus(text);
}

void FileTreePanel::cancelDownloads()
{
    if (!m_worker)
        return;
    int pending = 0;
    for (auto it = m_downloads.cbegin(); it != m_downloads.cend(); ++it) {
        if (it.value().finished)
            continue;
        m_worker->cancel(it.key());
        ++pending;
    }
    if (pending == 0)
        return;
    // 正在传的那个要等下个数据块才中断，先把按钮灰掉防止连点
    if (m_cancelDownloadAction)
        m_cancelDownloadAction->setEnabled(false);
    setStatus(QStringLiteral("正在取消 %1 个下载任务…").arg(pending));
}

void FileTreePanel::renameSelection()
{
    if (!m_model || !m_worker)
        return;
    // 改名一次只能改一个，多选时菜单项是灰的，这里再兜一层
    const QModelIndexList rows = selectedRows();
    if (rows.size() != 1)
        return;
    const QModelIndex current = rows.first();
    const QString path = m_model->pathForIndex(current);
    bool ok = false;
    const QString newName = QInputDialog::getText(this, QStringLiteral("重命名"),
                                                  QStringLiteral("新名称："), QLineEdit::Normal,
                                                  m_model->nameForIndex(current), &ok);
    if (!ok || newName.trimmed().isEmpty())
        return;
    const QString target = remotepath::join(remotepath::parent(path), newName.trimmed());
    enqueueStructural(SftpWorker::Op::Rename, path, target);
    setStatus(QStringLiteral("正在重命名…"));
}

void FileTreePanel::removeSelection()
{
    if (!m_model || !m_worker)
        return;
    const QModelIndexList rows = selectedRows();
    if (rows.isEmpty())
        return;
    if (rows.size() > 1) {
        const auto answer = QMessageBox::question(
            this, QStringLiteral("删除"),
            QStringLiteral("确认删除选中的 %1 项？文件夹会连同里面全部内容一起递归删除，此操作不可撤销。")
                .arg(rows.size()));
        if (answer != QMessageBox::Yes)
            return;
        for (const QModelIndex &row : rows)
            enqueueStructural(SftpWorker::Op::Remove, m_model->pathForIndex(row));
        setStatus(QStringLiteral("正在删除 %1 项…").arg(rows.size()));
        return;
    }
    const QModelIndex current = rows.first();
    const QString path = m_model->pathForIndex(current);
    const bool isDir = m_model->isDirIndex(current);
    const auto answer = QMessageBox::question(
        this, QStringLiteral("删除"),
        isDir ? QStringLiteral("确认递归删除文件夹 %1 及其全部内容？此操作不可撤销。").arg(path)
              : QStringLiteral("确认删除 %1 ？").arg(path));
    if (answer != QMessageBox::Yes)
        return;
    enqueueStructural(SftpWorker::Op::Remove, path);
    setStatus(QStringLiteral("正在删除…"));
}

void FileTreePanel::openSelection()
{
    if (!m_model || !m_worker)
        return;
    const QModelIndex current = selectedIndex();
    if (!current.isValid())
        return;
    if (m_model->isDirIndex(current)) {
        m_view->setExpanded(current, !m_view->isExpanded(current));
        return;
    }
    const QString remote = m_model->pathForIndex(current);
    const QString cacheDir = QStandardPaths::writableLocation(QStandardPaths::TempLocation)
        + QStringLiteral("/termdock");
    QDir().mkpath(cacheDir);
    const QString local = cacheDir + QLatin1Char('/') + m_model->nameForIndex(current);
    const quint64 id = m_worker->enqueue(SftpWorker::Op::Download, remote, local);
    m_openAfterDownload.insert(id, local);
    setStatus(QStringLiteral("下载完成后自动打开…"));
}

void FileTreePanel::copyRemotePath()
{
    if (!m_model)
        return;
    const QModelIndexList rows = selectedRows();
    if (rows.isEmpty())
        return;
    QStringList paths;
    for (const QModelIndex &row : rows)
        paths.append(m_model->pathForIndex(row));
    QApplication::clipboard()->setText(paths.join(QLatin1Char('\n')));
    setStatus(paths.size() == 1 ? QStringLiteral("已复制路径")
                                : QStringLiteral("已复制 %1 条路径").arg(paths.size()));
}

void FileTreePanel::showHeaderMenu(const QPoint &pos)
{
    if (!m_model)
        return;
    QHeaderView *header = m_view->header();
    QMenu menu(this);
    for (int column = 0; column < SftpModel::ColumnCount; ++column) {
        const QString label =
            m_model->headerData(column, Qt::Horizontal, Qt::DisplayRole).toString();
        QAction *action = menu.addAction(label);
        action->setCheckable(true);
        action->setChecked(!header->isSectionHidden(column));
        // 名称列藏起来就完全看不出是什么了，不许藏
        action->setEnabled(column != SftpModel::NameColumn);
        connect(action, &QAction::toggled, this, [header, column](bool visible) {
            header->setSectionHidden(column, !visible);
        });
    }
    menu.addSeparator();
    menu.addAction(QStringLiteral("列宽自适应内容"), this, [this]() {
        m_view->header()->resizeSections(QHeaderView::ResizeToContents);
    });
    menu.exec(header->mapToGlobal(pos));
}

void FileTreePanel::showContextMenu(const QPoint &pos)
{
    if (!m_model || !m_worker)
        return;
    const QModelIndex index = m_view->indexAt(pos);
    // 右键点在已选中的区里就保留整个多选；点在别的行上才改成单行，
    // 否则用户辛苦 Ctrl 出来的一批会被右键清掉
    if (index.isValid() && !m_view->selectionModel()->isSelected(index.siblingAtColumn(0)))
        m_view->setCurrentIndex(index);

    const QModelIndexList rows = selectedRows();
    const bool onEntry = index.isValid() && !rows.isEmpty();
    const bool single = rows.size() == 1;
    const QModelIndex first = rows.isEmpty() ? QModelIndex() : rows.first();
    const bool isDir = onEntry && m_model->isDirIndex(first);

    QMenu menu(this);
    if (onEntry) {
        if (single) {
            menu.addAction(isDir ? QStringLiteral("展开 / 收起") : QStringLiteral("打开（下载后预览）"),
                           this, &FileTreePanel::openSelection);
            menu.addAction(isDir ? QStringLiteral("下载整个文件夹…") : QStringLiteral("下载…"), this,
                           &FileTreePanel::downloadSelection);
        } else {
            menu.addAction(QStringLiteral("下载选中的 %1 项…").arg(rows.size()), this,
                           &FileTreePanel::downloadSelection);
        }
        menu.addSeparator();
        QAction *rename = menu.addAction(QStringLiteral("重命名…"), this,
                                         &FileTreePanel::renameSelection);
        rename->setEnabled(single);
        menu.addAction(single ? QStringLiteral("删除…")
                              : QStringLiteral("删除选中的 %1 项…").arg(rows.size()),
                       this, &FileTreePanel::removeSelection);
        menu.addSeparator();
        menu.addAction(single ? QStringLiteral("复制远程路径")
                              : QStringLiteral("复制 %1 条远程路径").arg(rows.size()),
                       this, &FileTreePanel::copyRemotePath);
        menu.addSeparator();
    }
    menu.addAction(QStringLiteral("新建文件夹…"), this, &FileTreePanel::makeDirectory);
    menu.addAction(QStringLiteral("新建文件…"), this, &FileTreePanel::makeFile);
    menu.addAction(QStringLiteral("上传文件…"), this, &FileTreePanel::uploadFiles);
    menu.addSeparator();
    menu.addAction(QStringLiteral("刷新"), this, &FileTreePanel::refreshCurrent);
    menu.exec(m_view->viewport()->mapToGlobal(pos));
}

} // namespace termdock
