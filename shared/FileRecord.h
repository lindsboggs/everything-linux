// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#ifndef KERYTHING_FILERECORD_H
#define KERYTHING_FILERECORD_H

#pragma pack(push, 1)

struct FileRecord {
    quint64 fsIndex;         // File System Index of record (48-bit MFT Index / 32-bit Inode Number)
    quint64 parentFsIndex;   // File System Index of parent record (48-bit MFT Index / 32-bit Inode Number)
    quint32 parentRecordIdx; // Parent's index in the 'records' vector (NOT File System Index)
    quint64 size;
    quint64 modificationTime;
    quint32 creationTime;     // Unix seconds; 0 = unknown or outside 1..UINT32_MAX
    quint32 nameOffset;      // Offset into the global string pool
    quint16 nameLen;
    quint8 flags;            // FileRecord_* bits below
};

/*
 * Optional per-record filesystem namespace metadata.
 *
 * Most filesystems use globally meaningful inode/MFT ids within the indexed
 * device, so FileRecord::fsIndex and FileRecord::parentFsIndex are sufficient.
 *
 * Btrfs object ids are only unique within a root/subvolume. Scanner IPC carries
 * one namespace pair per FileRecord. The compact GUI core dictionary-codes the
 * namespace in each compact record and reconstructs its parent namespace from
 * parent links, rather than retaining this sidecar.
 *
 *   identity:        (fsNamespace, fsIndex)
 *   parent identity: (parentFsNamespace, parentFsIndex)
 */
struct FileRecordNamespace {
    quint64 fsNamespace = 0;
    quint64 parentFsNamespace = 0;
};

#pragma pack(pop)

inline constexpr quint8 FileRecord_IsDir      = 0x01;
inline constexpr quint8 FileRecord_IsSymlink  = 0x02;
inline constexpr quint8 FileRecord_IsHidden   = 0x04;
inline constexpr quint8 FileRecord_IsSystem   = 0x08;
inline constexpr quint8 FileRecord_IsReadOnly = 0x10;

// Linux: hidden is a dot name; read-only is no write mode bits or an immutable /
// filesystem read-only inode attribute, not access() for the daemon's uid or a
// read-only mount. Unsupported attributes stay clear; unavailable dates stay 0.
inline constexpr quint32 fileRecordCreationTime(qint64 seconds) noexcept
{
    return seconds > 0 && static_cast<quint64>(seconds) <= 0xFFFFFFFFULL
        ? static_cast<quint32>(seconds) : 0;
}

static_assert(sizeof(FileRecord) == 47);

#endif // KERYTHING_FILERECORD_H
