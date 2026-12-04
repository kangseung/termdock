#pragma once

#include <QByteArray>
#include <QHash>
#include <QModelIndex>
#include <QSet>
#include <QTimer>
#include <QVector>
#include <QWidget>

#include "ssh/SftpWorker.h"

class QAction;
class QLabel;
class QLineEdit;
class QTreeView;
class QToolBar;

namespace termdock {

class SftpModel;

// 右侧文件树：SFTP 浏览。顶部只放「路径 + 刷新 + 上传」，
// 其余（新建文件/文件夹、重命名、删除、下载）都走右键菜单。
class FileTreePanel : public QWidget {
    Q_OBJECT

public:
    explicit FileTreePanel(QWidget *parent = nullptr);

    void attach(SftpModel *model, SftpWorker *worker);
    void detach();
    void setStatus(const QString &message);
    // 当前挂着的模型（MainWindow 用它判断要不要重新 attach）
    SftpModel *boundModel() const { return m_model; }

signals:
    // 用户点「重连」：MainWindow 负责重建这个标签页的 SFTP 通道
    void retryRequested();

protected:
    // 拖拽上传：监听文件树视口的 DragEnter/DragMove/Drop
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void setupUi();
    void showContextMenu(const QPoint &pos);
    void showHeaderMenu(const QPoint &pos);
    void refreshCurrent();
    void makeDirectory();
    void makeFile();
    void uploadFiles();
    void downloadSelection();
    void renameSelection();
    void removeSelection();
    void openSelection();
    void copyRemotePath();
    void updatePathLabel();
    // 表头：排序、列宽、列的显隐
    void applyHeaderDefaults();
    void applyAutoColumnWidths();
    // 多选：只取列 0 的行，并去掉“祖先目录也被选中”的重复项
    QModelIndexList selectedRows() const;
    // 批量下载的总进度/取消；进度按 id 聚合，单个文件的进度照旧直显
    void updateTransferStatus();
    void cancelDownloads();
    // 地址栏：回车跳转（支持 ~、绝对路径、相对当前目录），以及“上一级”
    void commitPathEdit();
    void navigateTo(const QString &target);
    void goUpOneLevel();
    // 切换标签时记住/恢复展开状态，别一换标签整棵树缩回去
    QStringList expandedPaths() const;
    void collectExpanded(const QModelIndex &parent, QStringList *out) const;
    // 会改变目录结构（新建/改名/删除/上传）的请求：记下操作完成后该刷新的目录
    quint64 enqueueStructural(SftpWorker::Op op, const QString &path,
                             const QString &path2 = QString());
    void refreshDirPath(const QString &path);
    void flushRefresh();
    // 拖拽落地目录：文件夹行就是它自己，文件行/空白处是当前目录
    QString dropTargetDir(const QPoint &pos) const;
    // 本地文件直接上传；本地文件夹先递归 mkdir 再传里面的文件（队列 FIFO 保证顺序）
    void uploadLocalPath(const QString &local, const QString &remoteDir);

    QModelIndex selectedIndex() const;
    QModelIndex currentDirectoryIndex() const;
    QString currentDirectory() const;

    QTreeView *m_view = nullptr;
    QToolBar *m_toolbar = nullptr;
    QLineEdit *m_pathEdit = nullptr;
    QLabel *m_status = nullptr;
    QAction *m_cancelDownloadAction = nullptr;
    SftpModel *m_model = nullptr;
    SftpWorker *m_worker = nullptr;
    QHash<quint64, QString> m_openAfterDownload; // 双击预览下载的文件，下载完成后自动打开
    QHash<quint64, QString> m_refreshDirs;
    // 批量下载：id → 单项状态，汇总出总进度；完成后清空
    struct DownloadItem {
        QString name;
        qint64 total = 0; // 0 = 目录，大小未知
        qint64 done = 0;
        bool finished = false;
        bool ok = true;
        bool cancelled = false;
    };
    QHash<quint64, DownloadItem> m_downloads;
    QString m_downloadTarget;
    QString m_lastTransferError;
    double m_lastSpeed = 0.0;
    bool m_autoColumnWidths = false;
    QByteArray m_headerState; // 列宽 / 显隐 / 排序指示，切标签时存下来再恢复
    // 拖拽/批量操作会短时间内产生很多次刷新，合并成一次
    QSet<QString> m_pendingRefreshPaths;
    QTimer m_refreshTimer;
    QString m_statusBeforeDrag;
    // attach() 建立的连接，detach() 时逐条断开，避免切换标签时信号重复发送
    QVector<QMetaObject::Connection> m_attached;
    // 每个模型上次离开时的展开路径（切回该标签时恢复）
    QHash<SftpModel *, QStringList> m_expandedByModel;
};

} // namespace termdock
