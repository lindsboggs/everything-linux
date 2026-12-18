// SPDX-License-Identifier: GPL-3.0-or-later
// $MFT run discovery from MFT record 0, including an $ATTRIBUTE_LIST (0x20)
// whose $DATA extents continue in extension MFT records. Synthetic records on
// an in-memory "disk": no device, no root.
#include "NtfsScannerEngine.h"

#include <QTest>

#include <algorithm>
#include <cstring>

using namespace NtfsScannerEngine;

namespace {
constexpr uint32_t RecordSize = 1024;
constexpr uint64_t ClusterSize = 4096;
constexpr uint16_t FirstAttribute = 56;

void pad8(std::vector<char> &bytes) {
    while (bytes.size() % 8)
        bytes.push_back(0);
}

template <typename T> void append(std::vector<char> &bytes, const T &value) {
    const auto *raw = reinterpret_cast<const char *>(&value);
    bytes.insert(bytes.end(), raw, raw + sizeof(T));
}

struct Run {
    uint64_t length;
    int64_t lcnDelta;
};

// Mapping pairs with 2-byte lengths and 4-byte signed LCN deltas.
std::vector<char> mappingPairs(const std::vector<Run> &runs) {
    std::vector<char> bytes;
    for (const auto &run : runs) {
        bytes.push_back(char(0x42));
        const auto length = uint16_t(run.length);
        const auto delta = int32_t(run.lcnDelta);
        append(bytes, length);
        append(bytes, delta);
    }
    bytes.push_back(0);
    return bytes;
}

std::vector<char> nonResidentAttribute(uint32_t type, uint16_t id, uint64_t startVcn, uint64_t endVcn,
                                       uint64_t dataSize, const std::vector<Run> &runs) {
    std::vector<char> bytes(sizeof(AttributeHeader) + sizeof(NonResidentHeader), 0);
    const auto pairs = mappingPairs(runs);
    bytes.insert(bytes.end(), pairs.begin(), pairs.end());
    pad8(bytes);
    AttributeHeader header{};
    header.type = type;
    header.length = uint32_t(bytes.size());
    header.nonResident = 1;
    header.attributeID = id;
    NonResidentHeader nonResident{};
    nonResident.startVcn = startVcn;
    nonResident.endVcn = endVcn;
    nonResident.mappingPairsOffset = uint16_t(sizeof(AttributeHeader) + sizeof(NonResidentHeader));
    nonResident.allocatedSize = (endVcn + 1 - startVcn) * ClusterSize;
    nonResident.dataSize = dataSize;
    nonResident.initializedSize = dataSize;
    std::memcpy(bytes.data(), &header, sizeof header);
    std::memcpy(bytes.data() + sizeof header, &nonResident, sizeof nonResident);
    return bytes;
}

std::vector<char> data(uint16_t id, uint64_t startVcn, uint64_t endVcn, uint64_t dataSize,
                       const std::vector<Run> &runs) {
    return nonResidentAttribute(0x80, id, startVcn, endVcn, dataSize, runs);
}

std::vector<char> listEntry(uint32_t type, uint64_t startVcn, uint64_t record, uint16_t id,
                            uint16_t recordLength = 32) {
    // A corrupt recordLength (e.g. 0) is written into a full-size entry.
    std::vector<char> bytes(std::max<std::size_t>(recordLength, 32), 0);
    AttributeListEntry entry{};
    entry.type = type;
    entry.recordLength = recordLength;
    entry.nameOffset = uint8_t(sizeof(AttributeListEntry));
    entry.startVcn = startVcn;
    entry.baseFileReference = record | (uint64_t(1) << 48); // sequence number 1
    entry.attributeId = id;
    std::memcpy(bytes.data(), &entry, sizeof entry);
    return bytes;
}

std::vector<char> concat(const std::vector<std::vector<char>> &parts) {
    std::vector<char> out;
    for (const auto &part : parts)
        out.insert(out.end(), part.begin(), part.end());
    return out;
}

std::vector<char> residentAttributeList(const std::vector<char> &value, uint16_t id = 7) {
    std::vector<char> bytes(sizeof(AttributeHeader) + sizeof(ResidentHeader), 0);
    bytes.insert(bytes.end(), value.begin(), value.end());
    pad8(bytes);
    AttributeHeader header{};
    header.type = 0x20;
    header.length = uint32_t(bytes.size());
    header.attributeID = id;
    ResidentHeader resident{};
    resident.dataLength = uint32_t(value.size());
    resident.dataOffset = uint16_t(sizeof(AttributeHeader) + sizeof(ResidentHeader));
    std::memcpy(bytes.data(), &header, sizeof header);
    std::memcpy(bytes.data() + sizeof header, &resident, sizeof resident);
    return bytes;
}

// An in-use MFT record without fixups (updateSequenceSize 0).
std::vector<char> record(uint64_t baseRecord, const std::vector<std::vector<char>> &attributes) {
    std::vector<char> bytes(RecordSize, 0);
    uint32_t offset = FirstAttribute;
    for (const auto &attribute : attributes) {
        std::memcpy(bytes.data() + offset, attribute.data(), attribute.size());
        offset += uint32_t(attribute.size());
    }
    const uint32_t end = 0xFFFFFFFF;
    std::memcpy(bytes.data() + offset, &end, sizeof end);
    offset += 8;
    MFT_RecordHeader header{};
    std::memcpy(header.signature, "FILE", 4);
    header.firstAttributeOffset = FirstAttribute;
    header.flags = 0x01;
    header.usedSize = offset;
    header.allocatedSize = RecordSize;
    header.baseFileRecord = baseRecord;
    std::memcpy(bytes.data(), &header, sizeof header);
    return bytes;
}

struct Disk {
    std::vector<char> bytes = std::vector<char>(1024 * ClusterSize, 0);
    void put(uint64_t offset, const std::vector<char> &value) {
        std::memcpy(bytes.data() + offset, value.data(), value.size());
    }
    DeviceReader reader() {
        return [this](uint64_t offset, char *out, uint64_t size) {
            if (offset > bytes.size() || size > bytes.size() - offset)
                return false;
            std::memcpy(out, bytes.data() + offset, size);
            return true;
        };
    }
};

struct Collected {
    bool ok = false;
    std::vector<MftRun> runs;
    uint64_t size = 0;
    std::string error;
};

Collected collect(std::vector<char> record0, Disk &disk) {
    Collected result;
    result.ok = collectMftDataRuns(record0.data(), RecordSize, ClusterSize, disk.reader(), result.runs, result.size,
                                   result.error);
    return result;
}

void compareRuns(const std::vector<MftRun> &actual, const std::vector<MftRun> &expected) {
    QCOMPARE(actual.size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        QCOMPARE(actual[i].virtualClusterNumber, expected[i].virtualClusterNumber);
        QCOMPARE(actual[i].logicalClusterNumber, expected[i].logicalClusterNumber);
        QCOMPARE(actual[i].length, expected[i].length);
    }
}

constexpr uint64_t MftLcn = 100; // record N of the first extent sits at MftLcn*ClusterSize + N*RecordSize
constexpr uint64_t SizeOf20Clusters = 20 * ClusterSize;

// Record 0: $DATA (id 1) covers VCN 0..9 in two runs; extension record 3
// holds $DATA (id 2) for VCN 10..19 at LCN 500.
std::vector<char> fragmentedRecord0(const std::vector<char> &listAttribute) {
    return record(0, {listAttribute, data(1, 0, 9, SizeOf20Clusters, {{5, MftLcn}, {5, 100}})});
}
std::vector<char> extensionRecord3(uint64_t base = uint64_t(1) << 48, uint64_t startVcn = 10) {
    return record(base, {data(2, startVcn, startVcn + 9, 0, {{10, 500}})});
}
std::vector<char> fragmentedList() {
    // Deliberately out of VCN order: the collector sorts by start VCN.
    return concat({listEntry(0x10, 0, 0, 0), listEntry(0x80, 10, 3, 2), listEntry(0x80, 0, 0, 1)});
}
const std::vector<MftRun> FragmentedRuns = {{0, 100, 5}, {5, 200, 5}, {10, 500, 10}};
} // namespace

class NtfsMftTest : public QObject {
    Q_OBJECT
  private Q_SLOTS:
    void singleDataAttributeWithoutList() {
        Disk disk;
        const auto result = collect(record(0, {data(1, 0, 9, 10 * ClusterSize, {{10, MftLcn}})}), disk);
        QVERIFY2(result.ok, result.error.c_str());
        QCOMPARE(result.size, 10 * ClusterSize);
        compareRuns(result.runs, {{0, 100, 10}});
    }

    void residentAttributeListFollowsExtensionRecord() {
        Disk disk;
        disk.put(MftLcn * ClusterSize + 3 * RecordSize, extensionRecord3());
        const auto result = collect(fragmentedRecord0(residentAttributeList(fragmentedList())), disk);
        QVERIFY2(result.ok, result.error.c_str());
        QCOMPARE(result.size, SizeOf20Clusters);
        compareRuns(result.runs, FragmentedRuns);
    }

    void nonResidentAttributeListIsReadFromItsClusters() {
        Disk disk;
        disk.put(MftLcn * ClusterSize + 3 * RecordSize, extensionRecord3());
        const auto list = fragmentedList();
        disk.put(50 * ClusterSize, list);
        const auto listAttribute = nonResidentAttribute(0x20, 7, 0, 0, list.size(), {{1, 50}});
        const auto result = collect(fragmentedRecord0(listAttribute), disk);
        QVERIFY2(result.ok, result.error.c_str());
        QCOMPARE(result.size, SizeOf20Clusters);
        compareRuns(result.runs, FragmentedRuns);
    }

    void malformedLayoutsFailInsteadOfReturningPartialRuns_data() {
        QTest::addColumn<int>("variant");
        QTest::addColumn<QString>("reason");
        QTest::newRow("gap between extents") << 0 << "not contiguous";
        QTest::newRow("duplicate start VCN") << 1 << "Duplicate";
        QTest::newRow("extension record of another file") << 2 << "does not belong to $MFT";
        QTest::newRow("extension record outside known extents") << 3 << "outside the known";
        QTest::newRow("zero-length list entry") << 4 << "attribute list entry";
        QTest::newRow("first extent only reachable through itself") << 5 << "outside the known";
        QTest::newRow("runs shorter than data size") << 6 << "do not cover";
        QTest::newRow("listed extent missing from its record") << 7 << "missing $DATA extent";
    }
    void malformedLayoutsFailInsteadOfReturningPartialRuns() {
        QFETCH(int, variant);
        QFETCH(QString, reason);
        Disk disk;
        const uint64_t extensionOffset = MftLcn * ClusterSize + 3 * RecordSize;
        std::vector<char> list = fragmentedList();
        std::vector<char> record0;
        switch (variant) {
        case 0:
            disk.put(extensionOffset, extensionRecord3(uint64_t(1) << 48, 12));
            list = concat({listEntry(0x80, 0, 0, 1), listEntry(0x80, 12, 3, 2)});
            break;
        case 1:
            disk.put(extensionOffset, extensionRecord3());
            list = concat({listEntry(0x80, 0, 0, 1), listEntry(0x80, 10, 3, 2), listEntry(0x80, 10, 3, 2)});
            break;
        case 2:
            disk.put(extensionOffset, extensionRecord3((uint64_t(1) << 48) | 7));
            break;
        case 3:
            list = concat({listEntry(0x80, 0, 0, 1), listEntry(0x80, 10, 1000, 2)});
            break;
        case 4:
            disk.put(extensionOffset, extensionRecord3());
            list = concat({listEntry(0x80, 0, 0, 1), listEntry(0x80, 10, 3, 2, 0)});
            break;
        case 5:
            // Record 3 would hold VCN 0, but locating record 3 needs VCN 0.
            disk.put(extensionOffset, extensionRecord3(uint64_t(1) << 48, 0));
            list = concat({listEntry(0x80, 0, 3, 2)});
            record0 = record(0, {residentAttributeList(list)});
            break;
        case 6:
            disk.put(extensionOffset, extensionRecord3());
            record0 = record(0, {residentAttributeList(list),
                                 data(1, 0, 9, 21 * ClusterSize, {{5, MftLcn}, {5, 100}})});
            break;
        case 7:
            disk.put(extensionOffset, record(uint64_t(1) << 48, {data(9, 10, 19, 0, {{10, 500}})}));
            break;
        }
        if (record0.empty())
            record0 = fragmentedRecord0(residentAttributeList(list));
        const auto result = collect(record0, disk);
        QVERIFY(!result.ok);
        QVERIFY(result.runs.empty());
        QCOMPARE(result.size, uint64_t(0));
        QVERIFY2(QString::fromStdString(result.error).contains(reason), result.error.c_str());
    }
};

QTEST_GUILESS_MAIN(NtfsMftTest)
#include "tst_ntfs_mft.moc"
