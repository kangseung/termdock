#pragma once

#include <QAbstractItemModel>
#include <QHash>
#include <QSet>
#include <QString>
#include <QVector>

#include "ssh/SftpTypes.h"

namespace termdock {

// 远端目录树的懒加载模型：只有展开的目录才会发 SFTP 请求。
class SftpModel : public QAbstractItemModel {
    Q_OBJECT

public:
    enum Column {
        NameColumn = 0,
        SizeColumn,
        TypeColumn,
        ModifiedColumn,
        ModeColumn,
        OwnerColumn,
        GroupColumn,
        ColumnCount,
    };

    explicit SftpModel(QObject *parent = nullptr);
    ~SftpModel() override;

    void setHomePath(const QString &path);
    QString homePath() const { return m_root ? m_root->entry.path : QString(); }
    // 登录后的家目录（~）。地址栏输入 ~ 时用它，不随“当前根目录”变化
    void setLoginHome(const QString &path) { m_loginHome = path; }
    QString loginHome() const { return m_loginHome; }
    QString pathForIndex(const QModelIndex &index) const;
    QString nameForIndex(const QModelIndex &index) const;
    bool isDirIndex(const QModelIndex &index) const;
    SftpEntry entryForIndex(const QModelIndex &index) const;
    QModelIndex indexForPath(const QString &path) const;

    // 表头点击排序：目录恒在前，具体比较规则见 sftpentry::less()
    void setSort(int column, Qt::SortOrder order);
    int sortColumn() const { return m_sortColumn; }
    Qt::SortOrder sortOrder() const { return m_sortOrder; }

    // 展开某个目录时调用：探一下它直接子目录的内容（只一层，已探过的不重复）
    void probeChildren(const QModelIndex &parent);
    void applyListing(const QString &path, const SftpEntryList &entries);
    void markLoadingFailed(const QString &path);
    void refresh(const QModelIndex &index = QModelIndex());

    QModelIndex index(int row, int column, const QModelIndex &parent = QModelIndex()) const override;
    QModelIndex parent(const QModelIndex &child) const override;
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role) const override;
    bool canFetchMore(const QModelIndex &parent) const override;
    void fetchMore(const QModelIndex &parent) override;
    // 未展开过的目录也要报“有子项”，否则视图不画展开箭头
    bool hasChildren(const QModelIndex &parent = QModelIndex()) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;

signals:
    // prefetch = true 是模型自己发的“探路”请求，界面不该为它改状态栏
    void listRequested(const QString &path, bool prefetch);

private:
    struct Node {
        SftpEntry entry;
        Node *parent = nullptr;
        QVector<Node *> children;
        bool fetched = false;
        bool loading = false;
    };

    Node *nodeFromIndex(const QModelIndex &index) const;
    QModelIndex indexForNode(const Node *node) const;
    void clearChildren(Node *node);
    void deleteNode(Node *node);
    void sortNode(Node *node);
    void collectNodes(Node *node, QVector<Node *> *out) const;
    // prefetch = true 时为“探路”请求：结果照样存进节点，但不再继续往下探
    void requestListing(Node *node, bool prefetch = false);
    void probeChildDirs(Node *node);
    void collectPath(Node *node, const QString &path, QVector<Node *> *out) const;

    Node *m_root = nullptr;
    QString m_loginHome;
    int m_sortColumn = NameColumn;
    Qt::SortOrder m_sortOrder = Qt::AscendingOrder;
    QHash<QString, QVector<Node *>> m_pending;
    QSet<QString> m_prefetchPaths;
    QSet<QString> m_probedDirs;  // 已经探过路的目录，避免重复探测
    QSet<QString> m_emptyDirs;   // 已确认是空的目录（刷新后也不画展开箭头）
};

} // namespace termdock
