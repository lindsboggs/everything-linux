// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef KERYTHING_INDEX_POLICY_H
#define KERYTHING_INDEX_POLICY_H
#include <QDir>
#include <QStringList>
#include "FileRecord.h"
// Absolute exclusions are case-sensitive on POSIX and case-insensitive on
// NTFS/FAT. Relative system entries are anchored at that volume's mount root.
struct IndexPolicy {
    bool operator==(const IndexPolicy &) const = default;
    bool includeHidden = true;
    bool includeSystem = true;
    QStringList excludedFolders;
    QStringList systemFolders;
    static QStringList defaultSystemFolders() {
        return {"/usr",
                "/var",
                "/etc",
                "/boot",
                "/opt",
                "/bin",
                "/sbin",
                "/lib",
                "/lib64",
                "/dev",
                "/proc",
                "/sys",
                "/run",
                "/lost+found",
                "/.snapshots",
                "/swap",
                "Windows",
                "Program Files",
                "Program Files (x86)",
                "ProgramData",
                "$Recycle.Bin",
                "System Volume Information",
                "Recovery",
                "Config.Msi",
                "$WinREAgent",
                "$WINDOWS.~BT",
                "$Windows.~WS",
                "MSOCache",
                "PerfLogs",
                "Documents and Settings"};
    }
    bool active() const { return !includeHidden || !includeSystem || !excludedFolders.isEmpty(); }
    bool attributesAllowed(quint8 flags) const {
        return (includeHidden || !(flags & FileRecord_IsHidden)) &&
               (includeSystem || !(flags & FileRecord_IsSystem));
    }
    bool pathAllowed(const QString &path, const QString &mount, bool nativeDos = false) const {
        auto sensitivity = nativeDos ? Qt::CaseInsensitive : Qt::CaseSensitive;
        auto within = [&](const QString &root) {
            auto clean = QDir::cleanPath(root);
            return path.compare(clean, sensitivity) == 0 ||
                   path.startsWith(clean == "/" ? clean : clean + '/', sensitivity);
        };
        for (const auto &entry : excludedFolders)
            if (!entry.isEmpty() && within(entry))
                return false;
        if (!includeSystem)
            for (const auto &entry : systemFolders) {
                if (entry.isEmpty())
                    continue;
                if (QDir::isAbsolutePath(entry)) {
                    if (!nativeDos && within(entry))
                        return false;
                } else if (nativeDos && within(QDir(mount).filePath(entry)))
                    return false;
            }
        return true;
    }
};
#endif
