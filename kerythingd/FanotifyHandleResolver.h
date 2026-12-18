// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#ifndef KERYTHINGD_FANOTIFYHANDLERESOLVER_H
#define KERYTHINGD_FANOTIFYHANDLERESOLVER_H

#include <QByteArray>
#include <QString>
#include <QtGlobal>

#include <optional>

struct ResolvedFanotifyHandle {
    bool ok = false;

    quint64 inode = 0;
    quint64 size = 0;
    qint64 modificationTime = 0;
    quint32 creationTime = 0;
    quint8 flags = 0;
    quint8 flagsMask = 0; // Only these bits are known; preserve other existing bits
    quint32 mode = 0;
    bool isDirectory = false;
    bool isSymlink = false;

    QString errorText;
};

class FanotifyHandleResolver {
public:
    explicit FanotifyHandleResolver(QString mountPoint, bool nativeNtfs = false, bool nativeFat = false);
    ~FanotifyHandleResolver();

    [[nodiscard]] ResolvedFanotifyHandle resolveObjectHandle(
        const QByteArray& handleBytes,
        qint32 handleType
    ) const;

    [[nodiscard]] ResolvedFanotifyHandle resolveChildByParentHandleAndName(
        const QByteArray& parentHandleBytes,
        qint32 parentHandleType,
        const QString& name
    ) const;

    // Btrfs root (subvolume) id of the entry `name` below the parent handle,
    // or std::nullopt when it cannot be determined.
    [[nodiscard]] std::optional<quint64> btrfsSubvolumeIdOfChild(
        const QByteArray& parentHandleBytes,
        qint32 parentHandleType,
        const QString& name
    ) const;

    QString pathForHandle(const QByteArray&, qint32) const;
    QString watchPathForHostPath(const QString&) const;
private:
    [[nodiscard]] int openMountFd(QString* errorText = nullptr) const;
    [[nodiscard]] int openHandle(
        const QByteArray& handleBytes,
        qint32 handleType,
        QString* errorText = nullptr,
        bool readOnly = false
    ) const;

    QString mountPoint_;
    bool nativeNtfs_ = false;
    bool nativeFat_ = false;
    mutable int mountFd_ = -1;
};

#endif // KERYTHINGD_FANOTIFYHANDLERESOLVER_H