#include <QDir>
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#include <algorithm>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include "../lib/utfcpp/utf8.h"

#include "NtfsScannerEngine.h"
#include "Protocol.h"

namespace NtfsScannerEngine {

    bool reportError(const ScannerHelper::ErrorCallback& onError, const QString& message) {
        std::cerr << message.toStdString() << "\n";

        if (onError) {
            onError(message);
        }

        return false;
    }

    bool readExact(std::ifstream& disk, char* data, std::streamsize size) {
        disk.read(data, size);
        return disk && disk.gcount() == size;
    }

    bool rangeFits(uint64_t offset, uint64_t length, uint64_t size) {
        return offset <= size && length <= size - offset;
    }

    // An attribute must hold at least its header, be 8-byte aligned as NTFS
    // requires, and end inside the record (checked in 64 bits).
    bool attributeLengthValid(uint32_t attrOffset, uint32_t length, uint32_t recordSize) {
        return length >= sizeof(AttributeHeader) &&
               (length % 8) == 0 &&
               static_cast<uint64_t>(attrOffset) + length <= recordSize;
    }

    bool residentHeaderFits(uint32_t attrOffset, const AttributeHeader* attr, uint32_t recordSize) {
        if (!attr || attr->nonResident != 0) {
            return false;
        }

        return rangeFits(
            static_cast<uint64_t>(attrOffset) + sizeof(AttributeHeader),
            sizeof(ResidentHeader),
            recordSize
        );
    }

    bool residentDataFits(
        uint32_t attrOffset,
        const AttributeHeader* attr,
        const ResidentHeader* resident,
        uint32_t recordSize
    ) {
        if (!attr || !resident || attr->nonResident != 0) {
            return false;
        }

        if (!rangeFits(attrOffset, attr->length, recordSize)) {
            return false;
        }

        if (resident->dataOffset > attr->length) {
            return false;
        }

        return resident->dataLength <= attr->length - resident->dataOffset;
    }

    bool nonResidentHeaderFits(uint32_t attrOffset, const AttributeHeader* attr, uint32_t recordSize) {
        if (!attr || attr->nonResident == 0) {
            return false;
        }

        return rangeFits(
            static_cast<uint64_t>(attrOffset) + sizeof(AttributeHeader),
            sizeof(NonResidentHeader),
            recordSize
        );
    }

    bool parseMftRuns(char* buffer, uint32_t attrOffset, uint32_t recordSize, std::vector<MftRun>& mftRuns,
                      uint64_t startVcn) {
        if (!buffer || !rangeFits(attrOffset, sizeof(AttributeHeader), recordSize)) {
            return false;
        }

        auto* attr = reinterpret_cast<AttributeHeader*>(buffer + attrOffset);

        if (attr->length == 0 ||
            !rangeFits(attrOffset, attr->length, recordSize) ||
            !nonResidentHeaderFits(attrOffset, attr, recordSize)) {
            return false;
        }

        auto* nonResident = reinterpret_cast<NonResidentHeader*>(
            buffer + attrOffset + sizeof(AttributeHeader));

        if (nonResident->mappingPairsOffset >= attr->length) {
            return false;
        }

        const uint64_t runlistOffset =
            static_cast<uint64_t>(attrOffset) + nonResident->mappingPairsOffset;

        const uint64_t runlistEnd =
            static_cast<uint64_t>(attrOffset) + attr->length;

        if (runlistOffset >= runlistEnd || runlistEnd > recordSize) {
            return false;
        }

        uint8_t* runPos = reinterpret_cast<uint8_t*>(buffer + runlistOffset);
        uint8_t* runEnd = reinterpret_cast<uint8_t*>(buffer + runlistEnd);

        // An extent's mapping pairs start at its own lowest VCN; the LCN delta
        // chain always restarts from 0.
        uint64_t currentVcn = startVcn;
        int64_t currentLcn = 0;

        while (runPos < runEnd && *runPos != 0) {
            uint8_t header = *runPos++;
            uint8_t lenSize = header & 0x0F; // How many bytes encode the length
            uint8_t offSize = (header >> 4) & 0x0F; // How many bytes encode the offset

            if (lenSize == 0 ||
                lenSize > 8 ||
                offSize > 8 ||
                runPos + lenSize + offSize > runEnd) {
                return false;
            }

            uint64_t runLen = 0;
            for (int i = 0; i < lenSize; ++i) {
                runLen |= static_cast<uint64_t>(*runPos++) << (i * 8);
            }

            int64_t runOff = 0;
            for (int i = 0; i < offSize; ++i) {
                runOff |= static_cast<int64_t>(*runPos++) << (i * 8);
            }

            // Sign extend the offset: NTFS offsets are relative and can be negative!
            if (offSize > 0 && (runOff & (1ULL << (offSize * 8 - 1)))) {
                for (int i = offSize; i < 8; ++i) {
                    runOff |= (0xFFULL << (i * 8));
                }
            }

            currentLcn += runOff;

            if (currentLcn < 0 || runLen == 0 ||
                runLen > std::numeric_limits<uint64_t>::max() - currentVcn) {
                return false;
            }

            mftRuns.push_back({ currentVcn, static_cast<uint64_t>(currentLcn), runLen });
            currentVcn += runLen;
        }

        return runPos < runEnd;
    }

    void applyFixups(char* buffer, uint32_t recordSize) {
        auto* header = reinterpret_cast<MFT_RecordHeader*>(buffer);

        if (recordSize < sizeof(MFT_RecordHeader)) {
            return;
        }

        if (header->updateSequenceSize == 0) {
            return;
        }

        const uint32_t updateSequenceBytes =
            static_cast<uint32_t>(header->updateSequenceSize) * sizeof(uint16_t);

        if (header->updateSequenceOffset > recordSize ||
            updateSequenceBytes > recordSize - header->updateSequenceOffset) {
            return;
        }

        // updateSequenceOffset is relative to the start of the record
        uint16_t* updateSequenceArray = reinterpret_cast<uint16_t*>(buffer + header->updateSequenceOffset);
        uint16_t sequenceNumber = updateSequenceArray[0];

        // Number of sectors (usually 2 for a 1024 byte record)
        // header->updateSequenceSize includes the sequence number itself, so we subtract 1
        int sectorCount = header->updateSequenceSize - 1;

        if (sectorCount <= 0) {
            return;
        }

        if (recordSize % static_cast<uint32_t>(sectorCount) != 0) {
            return;
        }

        // Use recordSize to determine the actual bytes per sector for this record
        uint32_t bytesPerSector = recordSize / sectorCount;

        for (int i = 0; i < sectorCount; ++i) {
            // The last 2 bytes of every sector
            uint32_t offset = ((i + 1) * bytesPerSector) - 2;

            // Safety check to prevent buffer overflow if MFT header is corrupt
            if (offset + 2 > recordSize) {
                break;
            }

            uint16_t* sectorEnd = reinterpret_cast<uint16_t*>(buffer + offset);

            // Safety check: if it doesn't match, the record is corrupt or partially written
            if (*sectorEnd != sequenceNumber) {
                // In a real recovery tool, you'd log a warning here
                continue;
            }

            // Replace the sequence number with the actual data from the array
            *sectorEnd = updateSequenceArray[i + 1];
        }
    }

    namespace {
        constexpr uint32_t kAttrTypeAttributeList = 0x20;
        constexpr uint32_t kAttrTypeData = 0x80;
        constexpr uint32_t kAttrTypeEnd = 0xFFFFFFFF;
        constexpr uint64_t kMftReferenceMask = 0xFFFFFFFFFFFFULL;
        // $ATTRIBUTE_LIST values stay far below this in practice (Windows caps
        // them at 256 KiB); anything larger is treated as corrupt.
        constexpr uint64_t kMaxAttributeListBytes = 1024 * 1024;
        constexpr std::size_t kMaxMftDataExtents = 65536;

        bool recordLayoutValid(const MFT_RecordHeader* header, uint32_t recordSize) {
            return recordSize >= sizeof(MFT_RecordHeader) &&
                   header->firstAttributeOffset >= sizeof(MFT_RecordHeader) &&
                   header->firstAttributeOffset < recordSize &&
                   header->usedSize >= header->firstAttributeOffset &&
                   header->usedSize <= recordSize;
        }

        // Visits a record's attributes until visit(offset, attr) returns true or
        // the end marker. Returns false on a malformed attribute length, which
        // also guarantees every step advances (no endless walk).
        template <typename Visit>
        bool forEachAttribute(char* record, uint32_t usedSize, uint32_t firstOffset, Visit&& visit) {
            uint32_t offset = firstOffset;
            while (static_cast<uint64_t>(offset) + sizeof(AttributeHeader) <= usedSize) {
                const auto* attr = reinterpret_cast<const AttributeHeader*>(record + offset);
                if (attr->type == kAttrTypeEnd) {
                    return true;
                }
                if (!attributeLengthValid(offset, attr->length, usedSize)) {
                    return false;
                }
                if (visit(offset, attr)) {
                    return true;
                }
                offset += attr->length;
            }
            return true;
        }

        bool failWith(std::string& errorText, const char* message) {
            errorText = message;
            return false;
        }

        // Device byte offset of `length` bytes at `mftByte` inside $MFT, using
        // only the runs collected so far. The range must sit inside one run.
        std::optional<uint64_t> mftByteToDevice(
            const std::vector<MftRun>& runs,
            uint64_t mftByte,
            uint64_t length,
            uint64_t bytesPerCluster)
        {
            if (length == 0 || mftByte > std::numeric_limits<uint64_t>::max() - (length - 1)) {
                return std::nullopt;
            }
            const uint64_t firstVcn = mftByte / bytesPerCluster;
            const uint64_t lastVcn = (mftByte + length - 1) / bytesPerCluster;
            for (const MftRun& run : runs) {
                if (firstVcn < run.virtualClusterNumber || firstVcn - run.virtualClusterNumber >= run.length) {
                    continue;
                }
                if (lastVcn - run.virtualClusterNumber >= run.length) {
                    return std::nullopt;
                }
                const uint64_t cluster = run.logicalClusterNumber + (firstVcn - run.virtualClusterNumber);
                if (cluster < run.logicalClusterNumber ||
                    cluster > std::numeric_limits<uint64_t>::max() / bytesPerCluster) {
                    return std::nullopt;
                }
                const uint64_t base = cluster * bytesPerCluster;
                const uint64_t within = mftByte % bytesPerCluster;
                if (within > std::numeric_limits<uint64_t>::max() - base) {
                    return std::nullopt;
                }
                return base + within;
            }
            return std::nullopt;
        }
    }

    bool collectMftDataRuns(char* record0, uint32_t mftRecordSize, uint64_t bytesPerCluster,
                            const DeviceReader& readDevice, std::vector<MftRun>& mftRuns,
                            uint64_t& totalMftSize, std::string& errorText)
    {
        mftRuns.clear();
        totalMftSize = 0;

        if (!record0 || bytesPerCluster == 0 || mftRecordSize == 0) {
            return failWith(errorText, "Invalid NTFS $MFT geometry");
        }

        const auto* header0 = reinterpret_cast<const MFT_RecordHeader*>(record0);
        if (!recordLayoutValid(header0, mftRecordSize)) {
            return failWith(errorText, "Invalid NTFS MFT record 0 attribute layout");
        }
        const uint32_t used0 = header0->usedSize;

        std::optional<uint32_t> listOffset;
        std::optional<uint32_t> dataOffset;
        if (!forEachAttribute(record0, used0, header0->firstAttributeOffset,
                              [&](uint32_t offset, const AttributeHeader* attr) {
                                  if (attr->type == kAttrTypeAttributeList && !listOffset) {
                                      listOffset = offset;
                                  } else if (attr->type == kAttrTypeData && attr->nameLength == 0 && !dataOffset) {
                                      dataOffset = offset;
                                  }
                                  return false;
                              })) {
            return failWith(errorText, "Invalid NTFS MFT record 0 attribute length");
        }

        std::vector<MftRun> runs;
        auto finish = [&](uint64_t dataSize) {
            if (runs.empty() || dataSize == 0) {
                return failWith(errorText, "Could not locate NTFS MFT data runs");
            }
            const MftRun& last = runs.back();
            const uint64_t endVcn = last.virtualClusterNumber + last.length;
            if (endVcn > std::numeric_limits<uint64_t>::max() / bytesPerCluster ||
                endVcn * bytesPerCluster < dataSize) {
                return failWith(errorText, "NTFS $MFT data runs do not cover its data size");
            }
            mftRuns = std::move(runs);
            totalMftSize = dataSize;
            return true;
        };

        if (!listOffset) {
            // Unfragmented enough for record 0 alone: one $DATA attribute.
            if (!dataOffset) {
                return failWith(errorText, "Could not locate NTFS MFT data runs");
            }
            const auto* attr = reinterpret_cast<const AttributeHeader*>(record0 + *dataOffset);
            if (!nonResidentHeaderFits(*dataOffset, attr, used0)) {
                return failWith(errorText, "Invalid NTFS $MFT data attribute");
            }
            const auto* nonResident = reinterpret_cast<const NonResidentHeader*>(
                record0 + *dataOffset + sizeof(AttributeHeader));
            if (nonResident->startVcn != 0 || !parseMftRuns(record0, *dataOffset, used0, runs, 0)) {
                return failWith(errorText, "Invalid NTFS $MFT data runs");
            }
            return finish(nonResident->dataSize);
        }

        // Read the $ATTRIBUTE_LIST value (resident or in its own clusters).
        std::vector<char> list;
        {
            const auto* attr = reinterpret_cast<const AttributeHeader*>(record0 + *listOffset);
            if (attr->nonResident == 0) {
                if (!residentHeaderFits(*listOffset, attr, used0)) {
                    return failWith(errorText, "Invalid NTFS $MFT attribute list");
                }
                const auto* resident = reinterpret_cast<const ResidentHeader*>(
                    record0 + *listOffset + sizeof(AttributeHeader));
                if (!residentDataFits(*listOffset, attr, resident, used0)) {
                    return failWith(errorText, "Invalid NTFS $MFT attribute list");
                }
                const char* begin = record0 + *listOffset + resident->dataOffset;
                list.assign(begin, begin + resident->dataLength);
            } else {
                if (!nonResidentHeaderFits(*listOffset, attr, used0)) {
                    return failWith(errorText, "Invalid NTFS $MFT attribute list");
                }
                const auto* nonResident = reinterpret_cast<const NonResidentHeader*>(
                    record0 + *listOffset + sizeof(AttributeHeader));
                if (nonResident->startVcn != 0 || nonResident->dataSize == 0 ||
                    nonResident->dataSize > kMaxAttributeListBytes) {
                    return failWith(errorText, "Invalid NTFS $MFT attribute list size");
                }
                std::vector<MftRun> listRuns;
                if (!parseMftRuns(record0, *listOffset, used0, listRuns, 0)) {
                    return failWith(errorText, "Invalid NTFS $MFT attribute list runs");
                }
                list.resize(static_cast<std::size_t>(nonResident->dataSize));
                uint64_t filled = 0;
                for (const MftRun& run : listRuns) {
                    if (filled == list.size()) {
                        break;
                    }
                    if (run.length > std::numeric_limits<uint64_t>::max() / bytesPerCluster ||
                        run.logicalClusterNumber > std::numeric_limits<uint64_t>::max() / bytesPerCluster) {
                        return failWith(errorText, "Invalid NTFS $MFT attribute list runs");
                    }
                    const uint64_t chunk = std::min<uint64_t>(list.size() - filled, run.length * bytesPerCluster);
                    if (!readDevice(run.logicalClusterNumber * bytesPerCluster, list.data() + filled, chunk)) {
                        return failWith(errorText, "Failed to read NTFS $MFT attribute list");
                    }
                    filled += chunk;
                }
                if (filled != list.size()) {
                    return failWith(errorText, "NTFS $MFT attribute list runs are shorter than its size");
                }
            }
        }

        struct DataExtent {
            uint64_t startVcn;
            uint64_t recordIndex;
            uint16_t attributeId;
        };
        std::vector<DataExtent> extents;
        for (std::size_t pos = 0; pos + sizeof(AttributeListEntry) <= list.size();) {
            const auto* entry = reinterpret_cast<const AttributeListEntry*>(list.data() + pos);
            if (entry->type == 0 && entry->recordLength == 0) {
                break; // zero padding after the last entry
            }
            if (entry->recordLength < sizeof(AttributeListEntry) || entry->recordLength > list.size() - pos) {
                return failWith(errorText, "Invalid NTFS $MFT attribute list entry");
            }
            if (entry->nameLength != 0 &&
                static_cast<uint32_t>(entry->nameOffset) + static_cast<uint32_t>(entry->nameLength) * 2 >
                    entry->recordLength) {
                return failWith(errorText, "Invalid NTFS $MFT attribute list entry name");
            }
            if (entry->type == kAttrTypeData && entry->nameLength == 0) {
                if (extents.size() >= kMaxMftDataExtents) {
                    return failWith(errorText, "Too many NTFS $MFT data extents");
                }
                extents.push_back({entry->startVcn, entry->baseFileReference & kMftReferenceMask, entry->attributeId});
            }
            pos += entry->recordLength;
        }

        if (extents.empty()) {
            return failWith(errorText, "NTFS $MFT attribute list has no $DATA entries");
        }
        std::stable_sort(extents.begin(), extents.end(),
                         [](const DataExtent& a, const DataExtent& b) { return a.startVcn < b.startVcn; });
        for (std::size_t i = 1; i < extents.size(); ++i) {
            if (extents[i].startVcn == extents[i - 1].startVcn) {
                return failWith(errorText, "Duplicate NTFS $MFT data extent in attribute list");
            }
        }

        // Each extension record is read once. Only runs from earlier (lower
        // VCN) extents locate it, so no record can describe its own position.
        std::unordered_map<uint64_t, std::vector<char>> extensionRecords;
        std::unordered_set<uint64_t> seenAttributes;
        uint64_t dataSize = 0;
        for (const DataExtent& extent : extents) {
            const uint64_t nextVcn = runs.empty() ? 0 : runs.back().virtualClusterNumber + runs.back().length;
            if (extent.startVcn != nextVcn) {
                return failWith(errorText, "NTFS $MFT data extents are not contiguous");
            }
            if (!seenAttributes.insert((extent.recordIndex << 16) | extent.attributeId).second) {
                return failWith(errorText, "Duplicate NTFS $MFT data extent in attribute list");
            }

            char* record = record0;
            if (extent.recordIndex != 0) {
                auto found = extensionRecords.find(extent.recordIndex);
                if (found == extensionRecords.end()) {
                    if (extent.recordIndex > std::numeric_limits<uint64_t>::max() / mftRecordSize) {
                        return failWith(errorText, "Invalid NTFS $MFT extension record reference");
                    }
                    const std::optional<uint64_t> deviceOffset = mftByteToDevice(
                        runs, extent.recordIndex * mftRecordSize, mftRecordSize, bytesPerCluster);
                    if (!deviceOffset) {
                        return failWith(errorText, "NTFS $MFT extension record lies outside the known $MFT extents");
                    }
                    std::vector<char> bytes(mftRecordSize);
                    if (!readDevice(*deviceOffset, bytes.data(), mftRecordSize)) {
                        return failWith(errorText, "Failed to read NTFS $MFT extension record");
                    }
                    const auto* extensionHeader = reinterpret_cast<const MFT_RecordHeader*>(bytes.data());
                    if (std::string_view(extensionHeader->signature, 4) != "FILE" ||
                        !(extensionHeader->flags & 0x01)) {
                        return failWith(errorText, "Invalid NTFS $MFT extension record");
                    }
                    applyFixups(bytes.data(), mftRecordSize);
                    // An extension record of $MFT must name record 0 as its base.
                    if (!recordLayoutValid(extensionHeader, mftRecordSize) ||
                        (extensionHeader->baseFileRecord & kMftReferenceMask) != 0) {
                        return failWith(errorText, "NTFS $MFT extension record does not belong to $MFT");
                    }
                    found = extensionRecords.emplace(extent.recordIndex, std::move(bytes)).first;
                }
                record = found->second.data();
            }

            const auto* recordHeader = reinterpret_cast<const MFT_RecordHeader*>(record);
            const uint32_t used = recordHeader->usedSize;
            std::optional<uint32_t> extentOffset;
            if (!forEachAttribute(record, used, recordHeader->firstAttributeOffset,
                                  [&](uint32_t offset, const AttributeHeader* attr) {
                                      if (attr->type == kAttrTypeData && attr->nameLength == 0 &&
                                          attr->attributeID == extent.attributeId) {
                                          extentOffset = offset;
                                          return true;
                                      }
                                      return false;
                                  })) {
                return failWith(errorText, "Invalid NTFS $MFT extension record attribute length");
            }
            if (!extentOffset) {
                return failWith(errorText, "NTFS $MFT attribute list names a missing $DATA extent");
            }
            const auto* attr = reinterpret_cast<const AttributeHeader*>(record + *extentOffset);
            if (!nonResidentHeaderFits(*extentOffset, attr, used)) {
                return failWith(errorText, "Invalid NTFS $MFT data attribute");
            }
            const auto* nonResident = reinterpret_cast<const NonResidentHeader*>(
                record + *extentOffset + sizeof(AttributeHeader));
            if (nonResident->startVcn != extent.startVcn) {
                return failWith(errorText, "NTFS $MFT data extent VCN does not match its attribute list entry");
            }
            const std::size_t before = runs.size();
            if (!parseMftRuns(record, *extentOffset, used, runs, extent.startVcn) || runs.size() == before) {
                return failWith(errorText, "Invalid NTFS $MFT data runs");
            }
            const MftRun& last = runs.back();
            if (last.virtualClusterNumber + last.length - 1 != nonResident->endVcn) {
                return failWith(errorText, "NTFS $MFT data extent runs do not match its VCN range");
            }
            if (extent.startVcn == 0) {
                dataSize = nonResident->dataSize; // only the first extent carries sizes
            }
        }

        return finish(dataSize);
    }

    bool processMftRecord(
        MFT_RecordHeader* header,
        char* buffer,
        uint32_t mftRecordSize,
        uint64_t mftIndex,
        NtfsDatabase& db,
        const ScannerHelper::FileRecordChunkCallback& onFileRecordChunk,
        const ScannerHelper::StringPoolChunkCallback& onStringPoolChunk)
    {
        if (!header || !buffer) {
            return true;
        }

        if (mftRecordSize < sizeof(MFT_RecordHeader) ||
            header->firstAttributeOffset < sizeof(MFT_RecordHeader) ||
            header->firstAttributeOffset >= mftRecordSize ||
            header->usedSize < header->firstAttributeOffset ||
            header->usedSize > mftRecordSize) {
            return true;
        }

        uint64_t baseIndex = mftIndex;
        bool isBaseRecord = true;

        if (header->baseFileRecord != 0) {
            // If the record has a reference to a base record, it implies that this
            // is an extension record. Get the base index.
            baseIndex = header->baseFileRecord & 0xFFFFFFFFFFFFULL;
            isBaseRecord = false;
        }

        if (db.metadataPass && isBaseRecord && !(header->flags & 0x02)) {
            return true; // Only directories (and their extension records) matter.
        }
        if (!db.metadataPass && baseIndex < 16 && baseIndex != 5) {
            return true; // NTFS reserved MFT records, not user-created $ names.
        }

        FileInfo info{};
        info.isDir = (header->flags & 0x02) != 0;
        info.mftIndex = baseIndex;
        uint32_t attrOffset = header->firstAttributeOffset;
        uint32_t recordSize = header->usedSize; // Use the size reported by the header

        std::vector<TempFileLink> allNames;

        uint64_t sizeFromData = 0;
        bool dataAttrFound = false;
        bool attributeListFound = false;

        // Iterate through all attributes in the record until we hit the 0xFFFFFFFF end marker
        // Safety: Ensure attrOffset starts within the buffer
        while (static_cast<uint64_t>(attrOffset) + sizeof(AttributeHeader) <= recordSize) {
            auto* attr = reinterpret_cast<AttributeHeader*>(buffer + attrOffset);

            // 0xFFFFFFFF is the end-of-attributes marker; its length field is
            // not meaningful, so test it before validating the length.
            if (attr->type == 0xFFFFFFFF) {
                break;
            }

            // A corrupt or crafted length must neither wrap the 32-bit offset
            // nor fail to advance it: every `attrOffset += attr->length` below
            // relies on this check to make the walk terminate.
            if (!attributeLengthValid(attrOffset, attr->length, recordSize)) {
                break;
            }

            if (attr->type == 0x10 && attr->nonResident == 0) { // $STANDARD_INFORMATION
                if (residentHeaderFits(attrOffset, attr, recordSize)) {
                    const auto* res = reinterpret_cast<const ResidentHeader*>(
                        buffer + attrOffset + sizeof(AttributeHeader));
                    if (residentDataFits(attrOffset, attr, res, recordSize) &&
                        res->dataLength >= sizeof(StandardInformationAttribute)) {
                        const auto* si = reinterpret_cast<const StandardInformationAttribute*>(
                            buffer + attrOffset + res->dataOffset);
                        info.modificationTime = ntfsFiletimeToUnixSeconds(si->modificationTime);
                        info.creationTime = fileRecordCreationTime(ntfsFiletimeToUnixSeconds(si->creationTime));
                        info.attributes = ((si->flags & 0x01) ? FileRecord_IsReadOnly : 0) |
                                          ((si->flags & 0x02) ? FileRecord_IsHidden : 0) |
                                          ((si->flags & 0x04) ? FileRecord_IsSystem : 0);
                        info.hasStandardInformation = true;
                    }
                }
            }
            else if (attr->type == 0x20) { // $ATTRIBUTE_LIST
                // Presence of the $ATTRIBUTE_LIST header indicates that there are
                // extension records which are related to this record.
                attributeListFound = true;
            }
            else if (attr->type == 0x30) { // $FILE_NAME
                // Check if attribute is Resident.
                // $FILE_NAME is expected to be resident.
                if (attr->nonResident == 0) {
                    if (!residentHeaderFits(attrOffset, attr, recordSize)) {
                        attrOffset += attr->length;
                        continue;
                    }

                    auto* res = reinterpret_cast<ResidentHeader*>(buffer + attrOffset + sizeof(AttributeHeader));

                    if (!residentDataFits(attrOffset, attr, res, recordSize)) {
                        attrOffset += attr->length;
                        continue;
                    }

                    const uint32_t nameDataOffset = attrOffset + res->dataOffset;

                    // Safety check: ensure the data offset and the FileNameAttribute struct fit
                    if (nameDataOffset + sizeof(FileNameAttribute) <= recordSize) {
                        auto* fn = reinterpret_cast<FileNameAttribute*>(buffer + nameDataOffset);

                        // Further safety: ensure the actual UTF-16 string fits in the record
                        // nameLength is in characters (2 bytes each)
                        if (nameDataOffset + offsetof(FileNameAttribute, name) + (fn->nameLength * 2) <= recordSize) {
                            // Derive isDir from $FILE_NAME::flags as well as from the MFT record header.
                            // This fixes extension records that carry a $FILE_NAME but whose MFT header does
                            // not set FILE_ATTRIBUTE_DIRECTORY.
                            if (fn->flags & FILE_ATTRIBUTE_DIRECTORY) {
                                info.isDir = true;
                            }

                            // MFT references are 64-bit, but only the first 48 bits are the record index.
                            // The top 16 bits are the "Sequence Number" used for consistency checks.
                            allNames.push_back({
                                utf16ToUtf8(fn->name, fn->nameLength),
                                fn->parentDirectory & 0xFFFFFFFFFFFFULL,
                                fn->namespaceType,
                                fn->dataSize
                            });

                            // Check if this name attribute indicates a reparse point (Symlink/Junction)
                            if (fn->flags & FILE_ATTRIBUTE_REPARSE_POINT) {
                                if (fn->reparseValue == IO_REPARSE_TAG_SYMLINK ||
                                    fn->reparseValue == IO_REPARSE_TAG_MOUNT_POINT) {
                                    info.isSymlink = true;
                                }
                            }
                        }
                    }
                }
#ifdef KERYTHING_ENABLE_LOGGING
                else {
                    /*
                     * $FILE_NAME is expected to be resident on NTFS. If it is marked
                     * non-resident, treat this attribute as malformed/unsupported and
                     * skip it. Implementing generic non-resident reads here would require
                     * disk access and runlist resolution in processMftRecord(), and would
                     * likely mask corrupt metadata rather than improve real-world scans.
                     */
                    std::cerr << "Skipping non-resident $FILE_NAME attribute"
                              << " mftIndex=" << mftIndex
                              << " attrOffset=" << attrOffset
                              << " attrLength=" << attr->length
                              << "\n";
                }
#endif
            }
            else if (attr->type == 0x80 && attr->nameLength == 0) { // $DATA (unnamed) (The actual file content)
                dataAttrFound = true;

                if (attr->nonResident == 0) {
                    if (!residentHeaderFits(attrOffset, attr, recordSize)) {
                        attrOffset += attr->length;
                        continue;
                    }

                    auto* res = reinterpret_cast<ResidentHeader*>(buffer + attrOffset + sizeof(AttributeHeader));

                    if (!residentDataFits(attrOffset, attr, res, recordSize)) {
                        attrOffset += attr->length;
                        continue;
                    }

                    // Resident: data is right here in the MFT record
                    sizeFromData = res->dataLength;
                } else {
                    if (!nonResidentHeaderFits(attrOffset, attr, recordSize)) {
                        attrOffset += attr->length;
                        continue;
                    }

                    // Non-resident: data is stored elsewhere, but we can still get the file size from the header
                    sizeFromData = reinterpret_cast<NonResidentHeader*>(buffer + attrOffset + sizeof(AttributeHeader))->dataSize;
                }
            }

            attrOffset += attr->length;
        }

        if (db.metadataPass) {
            if (info.isDir) {
                for (const auto& link : allNames) {
                    db.directoryParents.emplace_back(baseIndex, link.parent);
                    if (ScannerHelper::scanPolicy.active()) {
                        bool alias = link.namespaceType == 2 && std::any_of(allNames.begin(),allNames.end(),[&](const auto &other) {
                            return other.namespaceType != 2 && other.parent == link.parent;
                        });
                        if (!alias) db.policyDirectories.insert_or_assign(baseIndex,NtfsDatabase::PolicyDirectory{link.parent,link.name,info.attributes});
                    }
                }
            }
            return true;
        }

        // Check if record is a single record on its own, i.e. record is a base record
        // without has an attribute list (presence of an attribute list indicates that
        // there are extension records which are related to this record).
        //
        // If it's a single record on its own, we can add the file to the database now.
        // Otherwise, we need to wait until we have all records related to this file
        // to process them later.
        if (isBaseRecord && !attributeListFound) {
            // Record is on its own, we can add it to the database now.
            return finalizeAndAddFile(
                info,
                allNames,
                dataAttrFound,
                sizeFromData,
                db,
                onFileRecordChunk,
                onStringPoolChunk
            );
        }
        else {
            // Record is part of two or more records related to the file.
            // We need to wait until we have all records related to this file
            // before adding the file information to the database,
            // so that we can properly handle hard links and DOS aliases,
            // as well as capture missing file size or modification date.
            //
            // Note that almost all records in the MFT are going to be
            // base records on their own, so this logic isn't used much.
            // However, these files may either not appear in the index, or may
            // have missing file size or modification date without this step.
            //
            // On my two test drives, one had 0.4% and the other had 2.7%
            // of records which are related to multiple records.

            if (!dataAttrFound && allNames.empty() && !isBaseRecord) {
                // This extension record doesn't contain any information we care about.
                // Keep empty base records with $ATTRIBUTE_LIST, though: the base MFT
                // header is authoritative for flags such as "is directory", and losing
                // it can cause child paths to resolve at the mount root.
                return true;
            }

            db.extensionRecordFileInfos[baseIndex].emplace_back(
                std::move(allNames), // allNames is moved here
                info.isDir,
                info.isSymlink,
                mftIndex,
                dataAttrFound,
                sizeFromData,
                info.modificationTime,
                info.creationTime,
                info.attributes,
                info.hasStandardInformation
            );

            // Note for future me: 'allNames' is moved into the record - it must not be used afterward.
        }

        return true;
    }

    bool finalizeAndAddFile(
        FileInfo& info,
        const std::vector<TempFileLink>& allNames,
        bool dataAttrFound,
        uint64_t sizeFromData,
        NtfsDatabase& db,
        const ScannerHelper::FileRecordChunkCallback& onFileRecordChunk,
        const ScannerHelper::StringPoolChunkCallback& onStringPoolChunk)
    {
        // NTFS Gotcha: Files can have multiple names (Hard Links or DOS 8.3 aliases).
        // We filter out the DOS names to avoid duplicates in the complete file list.

        // Process gathered names
        // Filter out DOS/POSIX names ONLY if a Win32 name exists for the same record.
        // Usually, a DOS name is a duplicate of a Win32 name in the same parent folder.
        uint64_t sizeFromFileName = 0;
        for (const auto& entry : allNames) {
            bool isDuplicateDosName = false;
            if (entry.namespaceType == 2) { // DOS Namespace
                for (const auto& other : allNames) {
                    if (other.namespaceType != 2 && other.parent == entry.parent) {
                        isDuplicateDosName = true;
                        break;
                    }
                }
            }

            if (!isDuplicateDosName) {
                info.links.push_back({entry.name, entry.parent});

                // Prefer metadata from Win32 or Win32/DOS combined namespaces
                // Namespace: 0=POSIX, 1=Win32, 2=DOS, 3=Win32&DOS
                if (sizeFromFileName == 0 || entry.namespaceType == 1 || entry.namespaceType == 3) {
                    sizeFromFileName = entry.dataSize;
                }
                // FILE_NAME times are stale caches, never a substitute for SI.
                // Missing STANDARD_INFORMATION is represented by unknown (0).
            }
        }

        // If no DATA attribute was found (e.g. some directories or system files),
        // use the size cached in the filename attribute.
        info.size = dataAttrFound ? sizeFromData : sizeFromFileName;

        // Add file information to the database
        for (const auto& link : info.links) {
            if (link.name.empty()) {
                continue;
            }

            // Suppress reserved metadata and every name under its directories.
            // Ordinary names such as $SysReset at inode 36 remain visible.
            if ((info.mftIndex < 16 && info.mftIndex != 5) ||
                db.suppressedDirectories.contains(info.mftIndex) ||
                db.suppressedDirectories.contains(link.parentIndex)) {
                continue;
            }

            // Insert root directory as empty string to match EXT4 scanner behaviour
            if (link.name == ".") {
                if (!db.add(
                        "",
                        info.mftIndex,
                        link.parentIndex,
                        info.size,
                        info.modificationTime,
                        info.creationTime,
                        info.attributes,
                        info.isDir,
                        info.isSymlink,
                        onFileRecordChunk,
                        onStringPoolChunk)) {
                    return false;
                }

                continue;
            }

            if (!db.add(
                    link.name,
                    info.mftIndex,
                    link.parentIndex,
                    info.size,
                    info.modificationTime,
                    info.creationTime,
                    info.attributes,
                    info.isDir,
                    info.isSymlink,
                    onFileRecordChunk,
                    onStringPoolChunk)) {
                return false;
            }
        }

        return true;
    }

    bool processExtensionRecords(
        NtfsDatabase& db,
        const ScannerHelper::FileRecordChunkCallback& onFileRecordChunk,
        const ScannerHelper::StringPoolChunkCallback& onStringPoolChunk)
    {
        for (const auto& [baseMftIndex, extensionRecords] : db.extensionRecordFileInfos) {
            // Combine the data from all records that belong to the same base
            // MFT record, then finalize the file once.
            FileInfo info{};
            info.mftIndex = baseMftIndex;

            std::vector<TempFileLink> allNames;
            bool dataAttrFound = false;
            uint64_t sizeFromData = 0;

            for (const ExtensionFileInfo& fileInfo : extensionRecords) {
                info.isDir |= fileInfo.isDir;
                info.isSymlink |= fileInfo.isSymlink;
                if (fileInfo.hasStandardInformation) {
                    info.modificationTime = fileInfo.modificationTime;
                    info.creationTime = fileInfo.creationTime;
                    info.attributes = fileInfo.attributes;
                    info.hasStandardInformation = true;
                }

                if (fileInfo.dataAttrFound) {
                    dataAttrFound = true;
                    sizeFromData = std::max(sizeFromData, fileInfo.sizeFromData);
                }

                allNames.insert(
                    allNames.end(),
                    fileInfo.tempLinks.begin(),
                    fileInfo.tempLinks.end()
                );
            }

            // Ignore groups without names
            if (allNames.empty()) {
                continue;
            }

            if (!finalizeAndAddFile(
                    info,
                    allNames,
                    dataAttrFound,
                    sizeFromData,
                    db,
                    onFileRecordChunk,
                    onStringPoolChunk)) {
                return false;
            }
        }

        db.extensionRecordFileInfos.clear();
        return true;
    }

    std::string utf16ToUtf8(const char16_t* utf16_ptr, size_t length) {
        if (!utf16_ptr || length == 0) {
            return "";
        }

        std::string out;
        out.reserve(length * 2); // Pre-allocate to avoid multiple reallocs

        try {
            utf8::utf16to8(utf16_ptr, utf16_ptr + length, std::back_inserter(out));
        } catch (const utf8::invalid_utf16& e) {
            return "Invalid UTF-16 Data";
        }

        return out;
    }

    uint64_t ntfsFiletimeToUnixSeconds(uint64_t filetime100ns) {
        // NTFS FILETIME: 100ns intervals since 1601-01-01 (UTC)
        // Unix time: seconds since 1970-01-01 (UTC)
        static constexpr uint64_t kUnixEpochInFiletime100ns = 116444736000000000ULL; // 1970-01-01 in FILETIME units
        static constexpr uint64_t kTicksPerSecond = 10000000ULL;

        if (filetime100ns < kUnixEpochInFiletime100ns) {
            return 0;
        }

        return (filetime100ns - kUnixEpochInFiletime100ns) / kTicksPerSecond;
    }

    bool scanDevice(const QString& devicePath,
                    const ScannerHelper::FileRecordChunkCallback& onFileRecordChunk,
                    const ScannerHelper::StringPoolChunkCallback& onStringPoolChunk,
                    const ScannerHelper::ErrorCallback& onError,
                    const ScannerHelper::CancelCallback& shouldCancel,
                    const ScannerHelper::ProgressCallback& onProgress)
    {
        // Opening a disk device requires 'root' privileges on Linux.
        std::ifstream disk(devicePath.toStdString(), std::ios::binary);
        if (!disk) {
            std::perror("Error opening device");
            std::cerr << "Make sure to use sudo and the correct partition (e.g., /dev/sdc2).\n";
            return false;
        }

        NTFS_BootSector boot;

        // Step 1: Read the boot sector to find the start of the MFT
        if (!readExact(
                disk,
                reinterpret_cast<char*>(&boot),
                static_cast<std::streamsize>(sizeof(boot)))) {
            return reportError(
                onError,
                QStringLiteral("Failed to read NTFS boot sector from %1").arg(devicePath)
            );
        }

        if (std::string(boot.oemID, 8) != "NTFS    ") {
            return reportError(
                onError,
                QStringLiteral("%1 does not appear to be a valid NTFS partition").arg(devicePath)
            );
        }

        uint64_t bytesPerCluster = static_cast<uint64_t>(boot.bytesPerSector) * boot.sectorsPerCluster;
        uint64_t mftOffset = boot.mftStartLcn * bytesPerCluster;

        if (boot.bytesPerSector == 0 ||
            boot.sectorsPerCluster == 0 ||
            bytesPerCluster == 0) {
            return reportError(
                onError,
                QStringLiteral("Invalid NTFS cluster geometry for %1").arg(devicePath)
            );
        }

        // Determine Record Size: Usually 1024 bytes.
        // If clustersPerFileRecord is negative, size is 2^(abs(value)).
        // Computed in 64 bits; a shift of 31 or more (e.g. -128) would be
        // undefined and is rejected as invalid geometry instead.
        const int32_t clustersPerFileRecord = boot.clustersPerFileRecord;
        uint64_t mftRecordSize64 = 0;
        if (clustersPerFileRecord > 0) {
            mftRecordSize64 = static_cast<uint64_t>(clustersPerFileRecord) * bytesPerCluster;
        } else if (clustersPerFileRecord < 0 && -clustersPerFileRecord < 31) {
            mftRecordSize64 = uint64_t{1} << (-clustersPerFileRecord);
        }

        if (mftRecordSize64 < sizeof(MFT_RecordHeader) ||
            mftRecordSize64 > 1024 * 1024) {
            return reportError(
                onError,
                QStringLiteral("Invalid NTFS MFT record size %1 for %2")
                    .arg(mftRecordSize64)
                    .arg(devicePath)
            );
        }

        const uint32_t mftRecordSize = static_cast<uint32_t>(mftRecordSize64);

        std::cerr << "--- NTFS Volume Info ---" << "\n";
        std::cerr << "Bytes per Sector:    " << boot.bytesPerSector << "\n";
        std::cerr << "Sectors per Cluster: " << static_cast<int>(boot.sectorsPerCluster) << "\n";
        std::cerr << "MFT Start LCN:       " << boot.mftStartLcn << "\n";
        std::cerr << "MFT Offset (hex):    0x" << std::hex << mftOffset << std::dec << "\n";
        std::cerr << "Record Size:         " << mftRecordSize << " bytes\n";
        std::cerr << "------------------------" << "\n";

        if (mftOffset == 0 || mftRecordSize == 0) {
            std::cerr << "Invalid MFT parameters calculated. Struct alignment might be wrong.\n";
            return false;
        }

        std::vector<char> buffer(mftRecordSize);

        std::vector<MftRun> mftRuns;

        // Step 2: Read MFT Record 0 (The MFT's own entry) to find all fragments of the MFT.
        disk.seekg(mftOffset);
        if (!disk ||
            !readExact(
                disk,
                buffer.data(),
                static_cast<std::streamsize>(mftRecordSize))) {
            return reportError(
                onError,
                QStringLiteral("Failed to read NTFS MFT record 0 from %1").arg(devicePath)
            );
        }

        auto* mftHeader = reinterpret_cast<MFT_RecordHeader*>(buffer.data());

        if (std::string_view(mftHeader->signature, 4) != "FILE") {
            return reportError(
                onError,
                QStringLiteral("Invalid NTFS MFT record 0 signature for %1").arg(devicePath)
            );
        }

        applyFixups(buffer.data(), mftRecordSize);

        if (mftHeader->firstAttributeOffset >= mftRecordSize ||
            mftHeader->usedSize < mftHeader->firstAttributeOffset ||
            mftHeader->usedSize > mftRecordSize) {
            return reportError(
                onError,
                QStringLiteral("Invalid NTFS MFT record 0 attribute layout for %1").arg(devicePath)
            );
        }

        // All $DATA runs of $MFT, following an $ATTRIBUTE_LIST into extension
        // records when the MFT is too fragmented for record 0 alone.
        uint64_t totalMftSize = 0;
        {
            const DeviceReader readDevice = [&disk](uint64_t offset, char* data, uint64_t size) {
                if (offset > static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()) ||
                    size > static_cast<uint64_t>(std::numeric_limits<std::streamsize>::max())) {
                    return false;
                }
                disk.clear();
                disk.seekg(static_cast<std::streamoff>(offset));
                return disk && readExact(disk, data, static_cast<std::streamsize>(size));
            };

            std::string mftRunError;
            if (!collectMftDataRuns(buffer.data(), mftRecordSize, bytesPerCluster, readDevice,
                                    mftRuns, totalMftSize, mftRunError)) {
                return reportError(
                    onError,
                    QStringLiteral("%1 for %2").arg(QString::fromStdString(mftRunError), devicePath)
                );
            }
        }

        uint64_t totalRecords = totalMftSize / mftRecordSize;
        std::cerr << "MFT consists of " << mftRuns.size() << " fragments.\n";
        std::cerr << "Total MFT Records: " << totalRecords << "\n";

        // Batch processing buffer for scanning the MFT records (8MB)
        const size_t mftScanBatchSizeInRecords = (8 * 1024 * 1024) / mftRecordSize;
        std::vector<char> batchBuffer(mftScanBatchSizeInRecords * mftRecordSize);

        NtfsDatabase db{};
        db.records.reserve(NtfsDatabase::kRecordsPerIpcChunk);
        db.stringPool.reserve(NtfsDatabase::kRecordsPerIpcChunk * NtfsDatabase::kFileNameLengthHeuristic);
        db.totalStringPoolLength = 0;

        uint64_t scannedRecords = 0;

        if (onProgress) {
            onProgress(Protocol::ScanProgress{
                .phase = QStringLiteral("Reading MFT"),
                .unit = QStringLiteral("records"),
                .processed = 0,
                .total = totalRecords
            });
        }

        // Resolve reserved metadata ancestry with only compact directory pairs.
        // Two sequential MFT reads avoid retaining millions of file records, and
        // correctly handle metadata descendants appearing before their parents.
        db.metadataPass = true;
        for (int pass = 0; pass < 2; ++pass) {
            // Step 3: Collect all valid records.
            for (const auto& run : mftRuns) {
                if (shouldCancel && shouldCancel()) {
                    return false;
                }

                uint64_t runOffset = run.logicalClusterNumber * bytesPerCluster;
                uint64_t recordsInRun = (run.length * bytesPerCluster) / mftRecordSize;

                // Starting index for this specific fragment/run
                uint64_t runStartIndex = (run.virtualClusterNumber * bytesPerCluster) / mftRecordSize;

                for (uint64_t r = 0; r < recordsInRun; r += mftScanBatchSizeInRecords) {
                    if (shouldCancel && shouldCancel()) {
                        return false;
                    }

                    uint64_t toRead = std::min(mftScanBatchSizeInRecords, recordsInRun - r);
                    disk.seekg(runOffset + (r * mftRecordSize));

                    const uint64_t bytesToRead = toRead * mftRecordSize;
                    if (!disk ||
                        bytesToRead > static_cast<uint64_t>(std::numeric_limits<std::streamsize>::max()) ||
                        !readExact(
                            disk,
                            batchBuffer.data(),
                            static_cast<std::streamsize>(bytesToRead))) {
                        return reportError(
                            onError,
                            QStringLiteral("Failed to read NTFS MFT records from %1").arg(devicePath)
                        );
                    }

                    for (uint64_t i = 0; i < toRead; ++i) {
                        ++scannedRecords;

                        if (shouldCancel && shouldCancel()) {
                            return false;
                        }

                        // Notify progress
                        static constexpr uint64_t kProgressEvery = 4096; // must be power of two
                        if (onProgress && ((scannedRecords & (kProgressEvery - 1)) == 0)) {
                            onProgress(Protocol::ScanProgress{
                                .phase = db.metadataPass ? QStringLiteral("Reading MFT directory ancestry") : QStringLiteral("Reading MFT"),
                                .unit = QStringLiteral("records"),
                                .processed = scannedRecords,
                                .total = totalRecords
                            });
                        }

                        char* mftRecordPtr = batchBuffer.data() + (i * mftRecordSize);
                        auto* mftRecordHeader = reinterpret_cast<MFT_RecordHeader*>(mftRecordPtr);

                        // Check signature and 'In Use' flag
                        if (std::string_view(mftRecordHeader->signature, 4) != "FILE" || !(mftRecordHeader->flags & 0x01)) {
                            continue;
                        }

                        applyFixups(mftRecordPtr, mftRecordSize);
                        uint64_t mftRecordIndex = runStartIndex + r + i;

                        if (!processMftRecord(
                                mftRecordHeader,
                                mftRecordPtr,
                                mftRecordSize,
                                mftRecordIndex,
                                db,
                                onFileRecordChunk,
                                onStringPoolChunk)) {
                            if (onError) {
                                onError(QStringLiteral("NTFS scan was aborted while streaming file records"));
                            }

                            return false;
                        }
                    }
                }
            }

            if (db.metadataPass) {
                // Records 0..15 are reserved; record 5 is the visible volume root.
                for (uint64_t id = 0; id < 16; ++id) {
                    if (id != 5) db.suppressedDirectories.insert(id);
                }
                if (ScannerHelper::scanPolicy.active()) {
                    for (const auto &[id,dir] : db.policyDirectories) {
                        if (shouldCancel && shouldCancel()) return false;
                        if (id == 5) continue;
                        bool allowed = ScannerHelper::scanPolicy.attributesAllowed(dir.attributes);
                        std::vector<std::string_view> chain;
                        auto cur = id;
                        while (cur != 5 && chain.size() < 4096) {
                            auto it = db.policyDirectories.find(cur);
                            if (it == db.policyDirectories.end()) break;
                            chain.push_back(it->second.name); cur = it->second.parent;
                        }
                        QString path = ScannerHelper::scanMount;
                        for (auto it = chain.rbegin(); it != chain.rend(); ++it) path = QDir(path).filePath(QString::fromUtf8(it->data(),it->size()));
                        allowed &= ScannerHelper::scanPolicy.pathAllowed(path,ScannerHelper::scanMount,true);
                        if (!allowed) db.suppressedDirectories.insert(id);
                    }
                    if (!ScannerHelper::scanPolicy.pathAllowed(ScannerHelper::scanMount,ScannerHelper::scanMount,true)) db.suppressedDirectories.insert(5);
                    decltype(db.policyDirectories){}.swap(db.policyDirectories);
                }
                bool changed;
                do {
                    if (shouldCancel && shouldCancel()) {
                        return false;
                    }
                    changed = false;
                    for (const auto& [child, parent] : db.directoryParents) {
                        if (db.suppressedDirectories.contains(parent) && child != 5) {
                            changed |= db.suppressedDirectories.insert(child).second;
                        }
                    }
                } while (changed);
                std::vector<std::pair<uint64_t, uint64_t>>{}.swap(db.directoryParents);
                db.metadataPass = false;
                scannedRecords = 0;
            }
        } // MFT passes

        // Now that the whole MFT has been scanned, process records that were
        // deferred because they used $ATTRIBUTE_LIST / extension records.
        //
        // This must happen before the final chunk flush, otherwise directories
        // or files represented by extension records can be absent from the index,
        // causing their children to resolve as mount-root entries.
        if (!db.extensionRecordFileInfos.empty()) {
            if (!processExtensionRecords(
                    db,
                    onFileRecordChunk,
                    onStringPoolChunk)) {
                if (onError) {
                    onError(QStringLiteral("NTFS scan was aborted while streaming extension records"));
                }

                return false;
            }
        }

        // Flush remaining records
        if (!db.flush(onFileRecordChunk, onStringPoolChunk)) {
            if (onError) {
                onError(QStringLiteral("NTFS scan was aborted while flushing final records"));
            }

            return false;
        }

        // Report completion
        if (onProgress) {
            onProgress(Protocol::ScanProgress{
                .phase = QStringLiteral("Reading MFT"),
                .unit = QStringLiteral("records"),
                .processed = scannedRecords,
                .total = totalRecords
            });
        }

        return true;
    }

    bool NtfsDatabase::add(
        std::string_view name,
        uint64_t mftIndex,
        uint64_t parentMftIndex,
        uint64_t size,
        uint64_t mod,
        uint32_t created,
        uint8_t attributes,
        bool isDir,
        bool isSymlink,
        const ScannerHelper::FileRecordChunkCallback& onFileRecordChunk,
        const ScannerHelper::StringPoolChunkCallback& onStringPoolChunk)
    {
        if (!name.empty() && !ScannerHelper::scanPolicy.attributesAllowed(attributes)) return true;
        if (name.size() > std::numeric_limits<uint16_t>::max()) {
            return true;
        }

        if (stringPool.size() + name.length() > kMaxIpcBufferSizeBytes) {
            if (!flush(onFileRecordChunk, onStringPoolChunk)) {
                return false;
            }
        }

        FileRecord rec{};
        rec.fsIndex = mftIndex;
        rec.parentFsIndex = parentMftIndex;
        rec.parentRecordIdx = 0; // Initialize to 0, will be updated later in GUI code
        rec.size = size;
        rec.modificationTime = mod;
        rec.creationTime = created;
        rec.nameOffset = totalStringPoolLength;
        rec.nameLen = static_cast<uint16_t>(name.length());
        rec.flags = attributes;

        if (isDir) {
            rec.flags |= FileRecord_IsDir;
        }

        if (isSymlink) {
            rec.flags |= FileRecord_IsSymlink;
        }

        totalStringPoolLength += name.length();

        records.push_back(rec);
        stringPool.insert(stringPool.end(), name.begin(), name.end());

        if (records.size() >= kRecordsPerIpcChunk) {
            if (!flush(onFileRecordChunk, onStringPoolChunk)) {
                return false;
            }
        }

        return true;
    }

    bool NtfsDatabase::flush(
        const ScannerHelper::FileRecordChunkCallback& onFileRecordChunk,
        const ScannerHelper::StringPoolChunkCallback& onStringPoolChunk)
    {
        if (!records.empty()) {
            std::vector<FileRecord> fileRecordChunk = std::move(records);

            records.clear();
            records.reserve(kRecordsPerIpcChunk);

            if (!onFileRecordChunk(fileRecordChunk)) {
                std::cerr << "NTFS scan aborted by file record receiver\n";
                return false;
            }
        }

        if (!stringPool.empty()) {
            std::vector<char> stringPoolChunk = std::move(stringPool);

            stringPool.clear();
            stringPool.reserve(kMaxIpcBufferSizeBytes);

            if (!onStringPoolChunk(stringPoolChunk)) {
                std::cerr << "NTFS scan aborted by string pool receiver\n";
                return false;
            }
        }

        return true;
    }
}
