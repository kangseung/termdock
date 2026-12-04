#pragma once

#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QVector>

namespace termdock {

struct SftpEntry {
    QString name;
    QString path;
    bool isDir = false;
    bool isSymlink = false;
    bool isBrokenLink = false;   // 链接指向的目标不存在（stat 失败）
    qint64 size = 0;
    qint64 mtime = 0;
    quint32 mode = 0;
    // SFTP v3 的 readdir 不强制回 uid/gid：没回的时候列为空，不拿 0 冒充 root
    bool hasOwner = false;
    quint32 uid = 0;
    quint32 gid = 0;

    QString typeText() const
    {
        if (isBrokenLink)
            return QStringLiteral("断链");
        const QString base = isDir ? QStringLiteral("目录") : QStringLiteral("文件");
        return isSymlink ? QStringLiteral("链接→%1").arg(base) : base;
    }

    QString permissionsText() const
    {
        // 高位掩码用十六进制表示，避免八进制字面量的可移植性争议
        const quint32 type = mode & 0xF000u;
        QChar kind = QLatin1Char('-');
        if (type == 0x4000u)
            kind = QLatin1Char('d');
        else if (type == 0xA000u)
            kind = QLatin1Char('l');

        QString text(kind);
        const char *symbols = "rwx";
        // 权限位从 bit8 起算：shift=6 对应 owner 的 rwx，shift 递减三组到 other。
        // 原来从 8 起算会读到 setuid 位，显示成 d--xrwxrwx 这种错位结果。
        for (int shift = 6; shift >= 0; shift -= 3) {
            for (int bit = 2; bit >= 0; --bit) {
                const bool set = ((mode >> (shift + bit)) & 1u) != 0;
                text.append(QLatin1Char(set ? symbols[2 - bit] : '-'));
            }
        }
        return text;
    }
};

// 表头排序规则：目录永远排在文件前面（MobaXterm / WinSCP 都是这个习惯），
// 目录之间、文件之间再按点中的列比较。列序号和 SftpModel::Column 一一对应：
// 0 名称、1 大小、2 类型、3 修改时间、4 权限、5 所有者、6 所属组。
namespace sftpentry {

inline bool less(const SftpEntry &a, const SftpEntry &b, int column, Qt::SortOrder order)
{
    if (a.isDir != b.isDir)
        return a.isDir;

    int cmp = 0;
    switch (column) {
    case 1: // 大小
        cmp = a.size < b.size ? -1 : (a.size > b.size ? 1 : 0);
        break;
    case 2: // 类型
        cmp = a.typeText().compare(b.typeText());
        break;
    case 3: // 修改时间
        cmp = a.mtime < b.mtime ? -1 : (a.mtime > b.mtime ? 1 : 0);
        break;
    case 4: // 权限
        cmp = a.permissionsText().compare(b.permissionsText());
        break;
    case 5: // 所有者
        cmp = a.uid < b.uid ? -1 : (a.uid > b.uid ? 1 : 0);
        break;
    case 6: // 所属组
        cmp = a.gid < b.gid ? -1 : (a.gid > b.gid ? 1 : 0);
        break;
    default: // 名称
        cmp = a.name.compare(b.name, Qt::CaseInsensitive);
        break;
    }
    if (cmp != 0)
        return order == Qt::AscendingOrder ? cmp < 0 : cmp > 0;
    // 主键相同按名字升序兜底：排序结果稳定，刷新后行号不会来回跳
    return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
}

} // namespace sftpentry

// 远端路径是 POSIX 语义，绝不能用 QFileInfo 解析：Windows 上它会把文件名里的
// 反斜杠当成分隔符（Linux 允许文件名含 '\'），还会把 "a:b" 当成盘符，
// 于是"刷新哪个目录"和"上传到哪"都会算错。
namespace remotepath {

inline QString parent(const QString &path)
{
    if (path.isEmpty())
        return QString();
    const int slash = path.lastIndexOf(QLatin1Char('/'));
    if (slash < 0)
        return QStringLiteral(".");
    if (slash == 0)
        return QStringLiteral("/"); // 根目录的父目录还是根，不能返回空
    return path.left(slash);
}

inline QString baseName(const QString &path)
{
    const int slash = path.lastIndexOf(QLatin1Char('/'));
    return slash < 0 ? path : path.mid(slash + 1);
}

inline QString join(const QString &dir, const QString &name)
{
    if (dir.isEmpty())
        return name;
    if (dir.endsWith(QLatin1Char('/')))
        return dir + name;
    return dir + QLatin1Char('/') + name;
}

// POSIX 语义的路径规范化：处理 "."、".." 和重复斜杠，但绝不把 '\' 当分隔符。
// QDir::cleanPath 在 Windows 上会把反斜杠当分隔符，Linux 文件名里的 '\' 就被拆掉了。
inline QString normalize(const QString &path)
{
    if (path.isEmpty())
        return path;
    const bool absolute = path.startsWith(QLatin1Char('/'));
    QStringList parts;
    const QStringList rawParts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString &part : rawParts) {
        if (part == QLatin1String("."))
            continue;
        if (part == QLatin1String("..")) {
            if (!parts.isEmpty() && parts.last() != QLatin1String(".."))
                parts.removeLast();
            else if (!absolute)
                parts.append(part);
            continue;
        }
        parts.append(part);
    }
    const QString joined = parts.join(QLatin1Char('/'));
    if (absolute)
        return QLatin1Char('/') + joined;
    return joined.isEmpty() ? QStringLiteral(".") : joined;
}

} // namespace remotepath

using SftpEntryList = QVector<SftpEntry>;

} // namespace termdock

Q_DECLARE_METATYPE(termdock::SftpEntryList)
