// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#include "Preferences.h"
#include "AppIdentity.h"

#include <algorithm>
#include <atomic>

#include "SearchResultColumns.h"
#include "DeviceCapabilities.h"

Preferences::Preferences()
    : settings_(QStringLiteral("Reikooters"), QStringLiteral("Kerything"))
{
    initialize();
}

Preferences::Preferences(const QString& iniFilePath)
    : settings_(iniFilePath, QSettings::IniFormat)
{
    initialize();
}

void Preferences::writeValue(const QString& key, const QVariant& value)
{
    if (settings_.contains(key)) {
        // Values read back from the file are often strings ("true", "3");
        // compare in the written type, as every reader converts them.
        QVariant stored = settings_.value(key);
        if (stored.metaType() != value.metaType() && value.isValid()) stored.convert(value.metaType());
        if (stored == value) return;
    }
    settings_.setValue(key, value);
    dirty_ = true;
}

void Preferences::removeValue(const QString& key)
{
    bool present = settings_.contains(key);
    if (!present) { // a whole group, e.g. one filter's keys
        settings_.beginGroup(key);
        present = !settings_.allKeys().isEmpty();
        settings_.endGroup();
    }
    if (!present) return;
    settings_.remove(key);
    dirty_ = true;
}

void Preferences::commit()
{
    if (batchDepth_ > 0 || !dirty_) return;
    dirty_ = false;
    settings_.sync();
}

void Preferences::initialize()
{
    const Batch batch(*this);
    // Remove the private helper mounts recorded by older inventory code. That data
    // only exists from before startup, so scan every key once per process, not on
    // every Preferences construction.
    static std::atomic_bool privateMountsCleaned{false};
    if (!privateMountsCleaned.exchange(true)) for(const auto& key:settings_.allKeys()) {
        if(key.endsWith("lastKnownMountPoints")) {
            auto mounts=settings_.value(key).toStringList();const auto before=mounts;
            mounts.removeIf([](const QString& path){return AppIdentity::isPrivateMount(path);});
            if(mounts!=before)writeValue(key,mounts);
        } else if(key.endsWith("lastKnownPrimaryMountPoint")&&AppIdentity::isPrivateMount(settings_.value(key).toString()))writeValue(key,QString());
    }
    ensureDefaultSearchFilters();
    migrateDefaultSearchFilters();
    if (!settings_.value("indexedDevices/filesystemUuidMigration", false).toBool()) {
        // Migrate even absent drives using the UUID saved in phase-three preferences.
        auto ids = deviceIds();
        bool changed = false;
        for (const auto& oldId : QStringList(ids)) {
            auto pref = loadDevicePreference(oldId);
            if (!oldId.startsWith("partuuid:") || pref.uuid.isEmpty()) continue;
            const auto id = "uuid:" + pref.uuid.toLower();
            if (!ids.contains(id)) {
                pref.deviceId = id; pref.legacyDeviceId = oldId; pref.scanWhenUnmounted = false;
                saveDevicePreference(pref); ids << id;
            }
            ids.removeAll(oldId); removeValue("indexedDevices/devices/" + oldId); changed = true;
        }
        if (changed) setDeviceIds(ids);
        writeValue("indexedDevices/filesystemUuidMigration", true);
        commit();
    }

}

bool Preferences::autoRefreshResultsForLiveUpdates() const
{
    return settings_.value(
        QStringLiteral("liveUpdates/autoRefreshResults"),
        true
    ).toBool();
}

void Preferences::setAutoRefreshResultsForLiveUpdates(bool enabled)
{
    writeValue(QStringLiteral("liveUpdates/autoRefreshResults"), enabled);
    commit();
}

bool Preferences::createNewWindowOnLaunch() const
{
    return settings_.value(
        QStringLiteral("ui/createNewWindowOnLaunch"),
        false
    ).toBool();
}

void Preferences::setCreateNewWindowOnLaunch(bool enabled)
{
    writeValue(QStringLiteral("ui/createNewWindowOnLaunch"), enabled);
    commit();
}

bool Preferences::carryFilterToNewWindows() const
{
    return settings_.value(
        QStringLiteral("ui/carryFilterToNewWindows"),
        false
    ).toBool();
}

void Preferences::setCarryFilterToNewWindows(bool enabled)
{
    writeValue(QStringLiteral("ui/carryFilterToNewWindows"), enabled);
    commit();
}

bool Preferences::carrySearchOptionsToNewWindows() const
{
    return settings_.value(
        QStringLiteral("ui/carrySearchOptionsToNewWindows"),
        false
    ).toBool();
}

void Preferences::setCarrySearchOptionsToNewWindows(bool enabled)
{
    writeValue(QStringLiteral("ui/carrySearchOptionsToNewWindows"), enabled);
    commit();
}

bool Preferences::carrySearchTextToNewWindows() const
{
    return settings_.value(
        QStringLiteral("ui/carrySearchTextToNewWindows"),
        false
    ).toBool();
}

void Preferences::setCarrySearchTextToNewWindows(bool enabled)
{
    writeValue(QStringLiteral("ui/carrySearchTextToNewWindows"), enabled);
    commit();
}

bool Preferences::carryResultSortingToNewWindows() const
{
    return settings_.value(
        QStringLiteral("ui/carryResultSortingToNewWindows"),
        false
    ).toBool();
}

void Preferences::setCarryResultSortingToNewWindows(bool enabled)
{
    writeValue(QStringLiteral("ui/carryResultSortingToNewWindows"), enabled);
    commit();
}

bool Preferences::carryWindowSizeAndColumnWidthsToNewWindows() const
{
    return settings_.value(
        QStringLiteral("ui/carryWindowSizeAndColumnWidthsToNewWindows"),
        false
    ).toBool();
}

void Preferences::setCarryWindowSizeToNewWindows(bool enabled)
{
    writeValue(QStringLiteral("ui/carryWindowSizeAndColumnWidthsToNewWindows"), enabled);
    commit();
}

bool Preferences::showFiltersDropdown() const
{
    return settings_.value(
        QStringLiteral("ui/showFiltersDropdown"),
        false
    ).toBool();
}

void Preferences::setShowFiltersDropdown(bool enabled)
{
    writeValue(QStringLiteral("ui/showFiltersDropdown"), enabled);
    commit();
}

int Preferences::defaultSortColumn() const
{
    const int column = settings_.value(
        QStringLiteral("ui/defaultSortColumn"),
        SearchResultColumn::Name
    ).toInt();

    switch (column) {
        case SearchResultColumn::Name:
        case SearchResultColumn::Path:
        case SearchResultColumn::Size:
        case SearchResultColumn::DateModified:
        case SearchResultColumn::DateCreated:
        case SearchResultColumn::Attributes:
            return column;

        default:
            return SearchResultColumn::Name;
    }
}

void Preferences::setDefaultSortColumn(int column)
{
    switch (column) {
        case SearchResultColumn::Name:
        case SearchResultColumn::Path:
        case SearchResultColumn::Size:
        case SearchResultColumn::DateModified:
        case SearchResultColumn::DateCreated:
        case SearchResultColumn::Attributes:
            writeValue(QStringLiteral("ui/defaultSortColumn"), column);
            break;

        default:
            writeValue(QStringLiteral("ui/defaultSortColumn"), SearchResultColumn::Name);
            break;
    }

    commit();
}

Qt::SortOrder Preferences::defaultSortOrder() const
{
    const int order = settings_.value(
        QStringLiteral("ui/defaultSortOrder"),
        static_cast<int>(Qt::AscendingOrder)
    ).toInt();

    return order == static_cast<int>(Qt::DescendingOrder)
        ? Qt::DescendingOrder
        : Qt::AscendingOrder;
}

void Preferences::setDefaultSortOrder(Qt::SortOrder order)
{
    writeValue(
        QStringLiteral("ui/defaultSortOrder"),
        static_cast<int>(
            order == Qt::DescendingOrder
                ? Qt::DescendingOrder
                : Qt::AscendingOrder
        )
    );
    commit();
}

bool Preferences::sortDateDescendingFirst() const
{
    return settings_.value(
        QStringLiteral("ui/sortDateDescendingFirst"),
        true
    ).toBool();
}

void Preferences::setSortDateDescendingFirst(bool enabled)
{
    writeValue(QStringLiteral("ui/sortDateDescendingFirst"), enabled);
    commit();
}

bool Preferences::sortSizeDescendingFirst() const
{
    return settings_.value(
        QStringLiteral("ui/sortSizeDescendingFirst"),
        true
    ).toBool();
}

void Preferences::setSortSizeDescendingFirst(bool enabled)
{
    writeValue(QStringLiteral("ui/sortSizeDescendingFirst"), enabled);
    commit();
}

bool Preferences::showInFileManagerOnPathDoubleClick() const
{
    return settings_.value(
        QStringLiteral("ui/showInFileManagerOnPathDoubleClick"),
        false
    ).toBool();
}

void Preferences::setShowInFileManagerOnPathDoubleClick(bool enabled)
{
    writeValue(QStringLiteral("ui/showInFileManagerOnPathDoubleClick"), enabled);
    commit();
}

bool Preferences::showHighlightedSearchTerms() const
{
    return settings_.value(
        QStringLiteral("ui/showHighlightedSearchTerms"),
        true
    ).toBool();
}

void Preferences::setShowHighlightedSearchTerms(bool enabled)
{
    writeValue(QStringLiteral("ui/showHighlightedSearchTerms"), enabled);
    commit();
}

bool Preferences::hasAnyIndexedDevicePreferences() const
{
    return !deviceIds().isEmpty();
}

bool Preferences::isDeviceEnabled(const QString& deviceId) const
{
    if (deviceId.isEmpty()) {
        return false;
    }

    return loadDevicePreference(deviceId).enabled;
}

std::vector<IndexedDevicePreference> Preferences::indexedDevicePreferences() const
{
    const QStringList ids = deviceIds();

    std::vector<IndexedDevicePreference> out;
    out.reserve(static_cast<std::size_t>(ids.size()));

    for (const QString& id : ids) {
        out.push_back(loadDevicePreference(id));
    }

    return out;
}

std::optional<IndexedDevicePreference> Preferences::indexedDevicePreference(const QString& deviceId) const
{
    if (deviceId.isEmpty() || !deviceIds().contains(deviceId)) {
        return std::nullopt;
    }

    return loadDevicePreference(deviceId);
}

bool Preferences::initialDeviceSelectionCompleted() const
{
    return settings_.value(QStringLiteral("indexedDevices/initialSelectionCompleted"), false).toBool();
}

void Preferences::setInitialDeviceSelectionCompleted(bool completed)
{
    writeValue(QStringLiteral("indexedDevices/initialSelectionCompleted"), completed);
    commit();
}

void Preferences::setDeviceEnabled(const BlockDevice& blockDevice, bool enabled)
{
    if (blockDevice.deviceId.isEmpty()) {
        return;
    }

    const Batch batch(*this);
    QStringList ids = deviceIds();
    if (!ids.contains(blockDevice.deviceId)) {
        ids << blockDevice.deviceId;
        ids.sort();
        setDeviceIds(ids);
    }

    IndexedDevicePreference preference = loadDevicePreference(blockDevice.deviceId);
    preference.deviceId = blockDevice.deviceId;
    preference.enabled = enabled;
    preference.displayName = displayNameForBlockDevice(blockDevice);
    preference.fsType = blockDevice.fsType;
    preference.uuid = blockDevice.uuid;
    preference.partuuid = blockDevice.partuuid;
    preference.lastKnownDevNode = blockDevice.devNode;
    preference.lastKnownPrimaryMountPoint = blockDevice.primaryMountPoint;
    preference.lastKnownMountPoints = blockDevice.mountPoints;
    preference.lastSeenAt = QDateTime::currentDateTimeUtc();

    if (!DeviceCapabilities::deviceSupportsUnmountedScanning(blockDevice)) {
        preference.scanWhenUnmounted = false;
    }

    saveDevicePreference(preference);
}

void Preferences::saveIndexedDevicePreference(const IndexedDevicePreference& preference)
{
    if (preference.deviceId.isEmpty()) {
        return;
    }

    const Batch batch(*this);
    QStringList ids = deviceIds();
    if (!ids.contains(preference.deviceId)) {
        ids << preference.deviceId;
        ids.sort();
        setDeviceIds(ids);
    }

    saveDevicePreference(preference);
}

void Preferences::updateKnownDevices(const std::vector<BlockDevice>& blockDevices)
{
    // One settings rewrite for the whole device list, not one per drive.
    const Batch batch(*this);
    QStringList ids = deviceIds();

    for (const BlockDevice& blockDevice : blockDevices) {
        if (blockDevice.deviceId.isEmpty()) {
            continue;
        }

        if (!ids.contains(blockDevice.deviceId)) {
            ids << blockDevice.deviceId;
        }

        IndexedDevicePreference preference = loadDevicePreference(blockDevice.deviceId);
        preference.deviceId = blockDevice.deviceId;

        if (preference.displayName.isEmpty()) {
            preference.displayName = displayNameForBlockDevice(blockDevice);
        }

        preference.fsType = blockDevice.fsType;
        preference.uuid = blockDevice.uuid;
        preference.partuuid = blockDevice.partuuid;
        preference.lastKnownDevNode = blockDevice.devNode;
        preference.lastKnownPrimaryMountPoint = blockDevice.primaryMountPoint;
        preference.lastKnownMountPoints = blockDevice.mountPoints;
        preference.lastSeenAt = QDateTime::currentDateTimeUtc();

        if (!DeviceCapabilities::deviceSupportsUnmountedScanning(blockDevice)) {
            preference.scanWhenUnmounted = false;
        }

        saveDevicePreference(preference);
    }

    ids.removeDuplicates();
    ids.sort();
    setDeviceIds(ids);
}

void Preferences::markDeviceIndexed(const QString& deviceId)
{
    if (deviceId.isEmpty() || !deviceIds().contains(deviceId)) {
        return;
    }

    IndexedDevicePreference preference = loadDevicePreference(deviceId);
    preference.lastIndexedAt = QDateTime::currentDateTimeUtc();
    saveDevicePreference(preference);
}

QString Preferences::displayNameForBlockDevice(const BlockDevice& blockDevice)
{
    if (!blockDevice.label.trimmed().isEmpty()) {
        return blockDevice.label.trimmed();
    }

    if (!blockDevice.primaryMountPoint.trimmed().isEmpty()) {
        if (blockDevice.primaryMountPoint == QStringLiteral("/")) {
            return QStringLiteral("Root filesystem");
        }

        const QStringList parts = blockDevice.primaryMountPoint.split(
            QStringLiteral("/"),
            Qt::SkipEmptyParts
        );

        if (!parts.isEmpty()) {
            return parts.last();
        }

        return blockDevice.primaryMountPoint;
    }

    if (!blockDevice.fsType.trimmed().isEmpty()) {
        return blockDevice.fsType.toUpper() + QStringLiteral(" volume");
    }

    if (!blockDevice.devNode.trimmed().isEmpty()) {
        return blockDevice.devNode;
    }

    return QStringLiteral("Unknown volume");
}

QString Preferences::devicePreferenceKey(const QString& deviceId, const QString& key)
{
    return QStringLiteral("indexedDevices/devices/%1/%2").arg(deviceId, key);
}

QStringList Preferences::deviceIds() const
{
    return settings_.value(QStringLiteral("indexedDevices/deviceIds")).toStringList();
}

void Preferences::setDeviceIds(const QStringList& ids)
{
    writeValue(QStringLiteral("indexedDevices/deviceIds"), ids);
    commit();
}

IndexedDevicePreference Preferences::loadDevicePreference(const QString& deviceId) const
{
    IndexedDevicePreference preference;
    preference.deviceId = deviceId;
    preference.legacyDeviceId = settings_.value(devicePreferenceKey(deviceId, "legacyDeviceId")).toString();

    preference.enabled = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("enabled")), false).toBool();
    preference.displayName = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("displayName"))).toString();
    preference.fsType = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("fsType"))).toString();
    preference.uuid = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("uuid"))).toString();
    preference.partuuid = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("partuuid"))).toString();
    preference.lastKnownDevNode = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("lastKnownDevNode"))).toString();
    preference.lastKnownPrimaryMountPoint = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("lastKnownPrimaryMountPoint"))).toString();
    preference.lastKnownMountPoints = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("lastKnownMountPoints"))).toStringList();
    preference.scanWhenUnmounted = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("scanWhenUnmounted")), true).toBool();
    preference.showOfflineResults = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("showOfflineResults")), true).toBool();
    preference.liveUpdatesEnabled = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("liveUpdatesEnabled")), true).toBool();
    preference.saveIndexToDisk = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("saveIndexToDisk")), true).toBool();
    preference.refreshOnStartup = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("refreshOnStartup")), true).toBool();
    preference.lastSeenAt = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("lastSeenAt"))).toDateTime();
    preference.lastIndexedAt = settings_.value(devicePreferenceKey(deviceId, QStringLiteral("lastIndexedAt"))).toDateTime();

    return preference;
}

void Preferences::saveDevicePreference(const IndexedDevicePreference& preference)
{
    if (preference.deviceId.isEmpty()) {
        return;
    }

    writeValue(devicePreferenceKey(preference.deviceId, "legacyDeviceId"), preference.legacyDeviceId);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("enabled")), preference.enabled);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("displayName")), preference.displayName);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("fsType")), preference.fsType);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("uuid")), preference.uuid);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("partuuid")), preference.partuuid);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("lastKnownDevNode")), preference.lastKnownDevNode);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("lastKnownPrimaryMountPoint")), preference.lastKnownPrimaryMountPoint);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("lastKnownMountPoints")), preference.lastKnownMountPoints);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("scanWhenUnmounted")), preference.scanWhenUnmounted);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("showOfflineResults")), preference.showOfflineResults);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("liveUpdatesEnabled")), preference.liveUpdatesEnabled);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("saveIndexToDisk")), preference.saveIndexToDisk);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("refreshOnStartup")), preference.refreshOnStartup);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("lastSeenAt")), preference.lastSeenAt);
    writeValue(devicePreferenceKey(preference.deviceId, QStringLiteral("lastIndexedAt")), preference.lastIndexedAt);

    commit();
}

std::vector<SearchFilterPreference> Preferences::defaultSearchFilters()
{
    return {
        {QStringLiteral("audio"),QStringLiteral("Audio"),QStringLiteral("audio"),QStringLiteral("ext:aac;ac3;adt;adts;aif;aifc;aiff;amr;ape;au;cda;dts;ec3;fla;flac;lpcm;m1a;m2a;m3u;m3u8;m4a;m4b;m4p;mid;midi;mka;mp2;mp3;mpa;mpc;oga;ogg;opus;ra;rmi;snd;wav;wax;weba;wma")},
        {QStringLiteral("archives"),QStringLiteral("Archives"),QStringLiteral("zip"),QStringLiteral("ext:7z;ace;arj;bz2;cab;gz;gzip;jar;r00;r01;r02;r03;r04;r05;r06;r07;r08;r09;r10;r11;r12;r13;r14;r15;r16;r17;r18;r19;r20;r21;r22;r23;r24;r25;r26;r27;r28;r29;rar;tar;tbz2;tgz;txz;tzst;wmz;wsx;xz;z;zip;zst")},
        {QStringLiteral("documents"),QStringLiteral("Documents"),QStringLiteral("doc"),QStringLiteral("ext:asm;asmx;aspx;c;cc;cdxml;chm;cpp;cs;css;csv;cxx;def;diz;doc;docm;docx;dot;dotm;dotx;efu;epub;h;hpp;hta;htm;html;hxx;inc;ini;java;js;json;lua;md;mht;mhtml;mobi;nvr;odp;ods;odt;pdf;php;php3;pl;plg;potm;potx;ppam;pps;ppsm;ppsx;ppt;pptm;pptx;ps1xml;pssc;pub;py;rtf;sed;shtml;sldm;sldx;sql;text;thmx;tsv;txt;vb;vsd;wpd;wps;wri;x;xlam;xls;xlsb;xlsm;xlsx;xltm;xltx;xml;xsl")},
        {QStringLiteral("programs"),QStringLiteral("Programs"),QStringLiteral("exe"),QStringLiteral("ext:appimage;sh;run;bin;exe;msi")},
        {QStringLiteral("images"),QStringLiteral("Images"),QStringLiteral("image"),QStringLiteral("ext:3fr;ani;apng;ari;arw;avci;avcs;avif;avifs;bay;bmp;bpg;cap;cr2;cr3;crw;cur;dcr;dcs;dds;dib;dng;drf;eip;emf;erf;fff;gif;heic;heics;heif;heifs;hif;ico;iiq;jfi;jfif;jif;jpe;jpeg;jpg;jxl;jxr;k25;kdc;mef;mos;mrw;nef;nrw;orf;ori;pcx;pef;png;psb;psd;ptx;pxn;raf;raw;rle;rw2;rwl;sr2;srf;srw;svg;tga;tif;tiff;wdp;webp;wmf;x3f")},
        {QStringLiteral("videos"),QStringLiteral("Videos"),QStringLiteral("video"),QStringLiteral("ext:3g2;3gp;3gp2;3gpp;amv;asf;asx;avi;bdmv;bik;d2v;divx;drc;dsa;dsm;dss;dsv;dvr-ms;evo;f4v;flc;fli;flic;flv;hdmov;ifo;ivf;m1v;m2p;m2t;m2ts;m2v;m4v;mkv;mod;mov;mp2v;mp4;mp4v;mpe;mpeg;mpg;mpls;mpv2;mpv4;mts;ogm;ogv;ogx;pss;pva;qt;ram;ratdvd;rm;rmm;rmvb;roq;rpm;smil;smk;swf;tod;tp;tpr;ts;tts;uvu;vob;vp6;webm;wm;wmp;wmv;wmx;wvx")}
    };
}

QString Preferences::searchFilterKey(const QString& filterId, const QString& key)
{
    return QStringLiteral("searchFilters/filters/%1/%2").arg(filterId, key);
}

void Preferences::ensureDefaultSearchFilters()
{
    const QStringList ids = settings_.value(QStringLiteral("searchFilters/filterIds")).toStringList();

    if (!ids.isEmpty()) {
        return;
    }

    saveSearchFilters(defaultSearchFilters());
}

void Preferences::migrateDefaultSearchFilters()
{
    static constexpr int CurrentDefaultFilterMigrationVersion = 3;

    const int migrationVersion = settings_.value(
        QStringLiteral("searchFilters/defaultsMigrationVersion"),
        0
    ).toInt();

    if (migrationVersion >= CurrentDefaultFilterMigrationVersion) {
        return;
    }

    std::vector<SearchFilterPreference> filters = searchFilters();
    const std::vector<SearchFilterPreference> defaults = defaultSearchFilters();

    if (migrationVersion < 2) {
        QStringList existingMacros;

        for (const SearchFilterPreference& filter : filters) {
            const QString macro = filter.macro.trimmed();

            if (!macro.isEmpty()) {
                existingMacros << macro.toCaseFolded();
            }
        }

        for (const SearchFilterPreference& defaultFilter : defaults) {
            const QString defaultMacro = defaultFilter.macro.trimmed();

            if (defaultMacro.isEmpty()) {
                continue;
            }

            auto existing = std::ranges::find_if(
                filters,
                [&](const SearchFilterPreference& filter) {
                    return filter.id == defaultFilter.id;
                }
            );

            if (existing == filters.end()) {
                if (!existingMacros.contains(defaultMacro.toCaseFolded())) {
                    filters.push_back(defaultFilter);
                    existingMacros << defaultMacro.toCaseFolded();
                }

                continue;
            }

            if (existing->macro.trimmed().isEmpty() &&
                !existingMacros.contains(defaultMacro.toCaseFolded())) {
                existing->macro = defaultMacro;
                existingMacros << defaultMacro.toCaseFolded();
            }
        }
    }

    if (migrationVersion < 3) {
        for (auto &filter:filters) if (filter.id == "audio" && filter.macro == "audio" && filter.query == "ext:aac;aif;aifc;aiff;au;flac;m3u;m3u8;m4a;m4b;mid;midi;mka;mp2;mp3;mpa;pls;ogg;opus;ra;rmi;voc;wav;wma;xspf") {
            auto it=std::ranges::find_if(defaults,[&](const auto &d) {return d.id==filter.id;});
            if(it!=defaults.end())filter=*it;
        }
        for (auto &filter:filters) if (filter.id == "images" && filter.macro == "image" && filter.query == "ext:ani;apng;avif;bmp;cur;gif;heic;heif;ico;jpe;jpeg;jpg;jxl;pcx;png;psd;svg;tga;tif;tiff;webp;wmf;xcf") {
            auto it=std::ranges::find_if(defaults,[&](const auto &d) {return d.id==filter.id;});
            if(it!=defaults.end())filter=*it;
        }
        for (auto &filter:filters) if (filter.id == "videos" && filter.macro == "video" && filter.query == "ext:3g2;3gp;asf;avi;divx;f4v;flv;m2t;m2ts;m2v;m4v;mkv;mov;mp2v;mp4;mpe;mpeg;mpg;mpv;mts;ogm;ogv;qt;rm;rmvb;ts;vob;webm;wmv") {
            auto it=std::ranges::find_if(defaults,[&](const auto &d) {return d.id==filter.id;});
            if(it!=defaults.end())filter=*it;
        }
        for (auto &filter:filters) if (filter.id == "documents" && filter.macro == "doc" && filter.query == "ext:chm;csv;djvu;doc;docm;docx;dot;dotm;dotx;epub;fb2;htm;html;log;md;mht;mhtml;odg;odp;ods;odt;ott;pages;pdf;pot;potm;potx;pps;ppsm;ppsx;ppt;pptm;pptx;rst;rtf;tex;txt;wpd;wps;xls;xlsb;xlsm;xlsx;xlt;xltm;xltx;xml") {
            auto it=std::ranges::find_if(defaults,[&](const auto &d) {return d.id==filter.id;});
            if(it!=defaults.end())filter=*it;
        }
        for (auto &filter:filters) if (filter.id == "archives" && filter.macro == "archive" && filter.query == "ext:7z;appimage;bz2;cab;deb;gz;iso;jar;lz;lz4;lzma;pkg;rar;rpm;squashfs;tar;tbz2;tgz;tlz;txz;war;xar;xz;zip;zst") {
            auto it=std::ranges::find_if(defaults,[&](const auto &d) {return d.id==filter.id;});
            if(it!=defaults.end())filter=*it;
        }
        for (const auto &def : defaults) {
            if (std::ranges::none_of(filters,[&](const auto &f) { return f.macro == def.macro; })) {
                auto added = def; added.id = "phase3-"+def.id; filters.push_back(added);
            }
        }
    }
    saveSearchFilters(filters);

    writeValue(
        QStringLiteral("searchFilters/defaultsMigrationVersion"),
        CurrentDefaultFilterMigrationVersion
    );
    commit();
}

std::vector<SearchFilterPreference> Preferences::searchFilters() const
{
    const QStringList ids = settings_.value(QStringLiteral("searchFilters/filterIds")).toStringList();

    std::vector<SearchFilterPreference> out;
    out.reserve(static_cast<std::size_t>(ids.size()));

    for (const QString& id : ids) {
        if (id.trimmed().isEmpty()) {
            continue;
        }

        SearchFilterPreference filter;
        filter.id = id;
        filter.name = settings_.value(searchFilterKey(id, QStringLiteral("name"))).toString();
        filter.macro = settings_.value(searchFilterKey(id, QStringLiteral("macro"))).toString();
        filter.query = settings_.value(searchFilterKey(id, QStringLiteral("query"))).toString();

        if (!filter.name.trimmed().isEmpty() && !filter.query.trimmed().isEmpty()) {
            out.push_back(std::move(filter));
        }
    }

    return out;
}

void Preferences::saveSearchFilters(const std::vector<SearchFilterPreference>& filters)
{
    const Batch batch(*this);
    const QStringList oldIds = settings_.value(QStringLiteral("searchFilters/filterIds")).toStringList();

    QStringList ids;
    QStringList macros;

    for (const SearchFilterPreference& filter : filters) {
        const QString id = filter.id.trimmed();
        const QString name = filter.name.trimmed();
        const QString macro = filter.macro.trimmed();
        const QString query = filter.query.trimmed();

        if (id.isEmpty() || name.isEmpty() || query.isEmpty()) {
            continue;
        }

        if (ids.contains(id)) {
            continue;
        }

        if (!macro.isEmpty()) {
            const QString foldedMacro = macro.toCaseFolded();
            if (macros.contains(foldedMacro)) {
                continue;
            }

            macros << foldedMacro;
        }

        ids << id;
        writeValue(searchFilterKey(id, QStringLiteral("name")), name);
        writeValue(searchFilterKey(id, QStringLiteral("macro")), macro);
        writeValue(searchFilterKey(id, QStringLiteral("query")), query);
    }

    // Kept filters were rewritten in place (unchanged values skipped); only
    // filters that are gone lose their keys.
    for (const QString& oldId : oldIds) {
        if (!ids.contains(oldId)) {
            removeValue(QStringLiteral("searchFilters/filters/%1").arg(oldId));
        }
    }

    writeValue(QStringLiteral("searchFilters/filterIds"), ids);
    commit();
}

void Preferences::restoreDefaultSearchFilters()
{
    std::vector<SearchFilterPreference> filters = searchFilters();
    const std::vector<SearchFilterPreference> defaults = defaultSearchFilters();

    for (const SearchFilterPreference& defaultFilter : defaults) {
        auto existing = std::ranges::find_if(
            filters,
            [&](const SearchFilterPreference& filter) {
                return filter.id == defaultFilter.id;
            }
        );

        if (existing == filters.end()) {
            filters.push_back(defaultFilter);
        } else {
            *existing = defaultFilter;
        }
    }

    saveSearchFilters(filters);
}
bool Preferences::searchOption(const QString &name) const {
    return settings_.value("search/"+name, false).toBool();
}
void Preferences::setSearchOption(const QString &name, bool value) {
    writeValue("search/"+name,value); commit();
}
IndexPolicy Preferences::indexPolicy() const {
    IndexPolicy p;
    p.includeHidden = settings_.value("index/includeHidden",true).toBool();
    p.includeSystem = settings_.value("index/includeSystem",true).toBool();
    p.excludedFolders = settings_.value("index/excludedFolders").toStringList();
    p.systemFolders = settings_.value("index/systemFolders",IndexPolicy::defaultSystemFolders()).toStringList();
    return p;
}
void Preferences::setIndexPolicy(const IndexPolicy &p) {
    writeValue("index/includeHidden",p.includeHidden);
    writeValue("index/includeSystem",p.includeSystem);
    writeValue("index/excludedFolders",p.excludedFolders);
    writeValue("index/systemFolders",p.systemFolders); commit();
}

std::vector<BookmarkPreference> Preferences::bookmarks() const {
    std::vector<BookmarkPreference> out;
    for (const auto& value : settings_.value("bookmarks/items").toList()) {
        const auto m = value.toMap();
        BookmarkPreference b;
        b.id = m.value("id").toString();
        b.name = m.value("name").toString();
        b.query = m.value("query").toString();
        b.kind = m.value("kind").toString();
        b.sortColumn = std::clamp(m.value("column").toInt(), 0, SearchResultColumn::Count - 1);
        b.sortOrder = m.value("order").toInt() == 1 ? 1 : 0;
        b.grid = m.value("grid").toBool();
        b.thumbnailSize = m.value("size", 128).toInt();
        b.filterId = m.value("filterId").toString();
        b.filterName = m.value("filterName").toString();
        b.filterQuery = m.value("filterQuery").toString();
        b.macro = m.value("macro").toString();
        b.hasSearchOptions = m.value("hasSearchOptions", false).toBool();
        b.matchCase = m.value("matchCase", false).toBool();
        b.matchPath = m.value("matchPath", false).toBool();
        b.wholeWord = m.value("wholeWord", false).toBool();
        b.regex = m.value("regex", false).toBool();
        b.ignoreAccents = m.value("ignoreAccents", false).toBool();
        b.searchContent = m.value("searchContent", false).toBool();
        b.columnState = m.value("columnState").toByteArray();
        out.push_back(std::move(b));
    }
    return out;
}
void Preferences::saveBookmarks(const std::vector<BookmarkPreference>& bookmarks) {
    QVariantList list;
    for (const auto& b : bookmarks) list << QVariantMap{{"id",b.id},{"name",b.name},{"query",b.query},{"kind",b.kind},
        {"column",b.sortColumn},{"order",b.sortOrder},{"grid",b.grid},{"size",b.thumbnailSize},
        {"filterId",b.filterId},{"filterName",b.filterName},{"filterQuery",b.filterQuery},
        {"macro",b.macro},{"hasSearchOptions",b.hasSearchOptions},{"matchCase",b.matchCase},
        {"matchPath",b.matchPath},{"wholeWord",b.wholeWord},{"regex",b.regex},
        {"ignoreAccents",b.ignoreAccents},{"searchContent",b.searchContent},{"columnState",b.columnState}};
    writeValue("bookmarks/items", list); commit();
}

bool Preferences::searchHistoryEnabled() const {
    return settings_.value("searchHistory/enabled", false).toBool();
}
void Preferences::setSearchHistoryEnabled(bool enabled) {
    writeValue("searchHistory/enabled", enabled); commit();
}
QStringList Preferences::searchHistory() const {
    auto items = settings_.value("searchHistory/items").toStringList();
    items.removeAll(QString());
    if (items.size() > MaxSearchHistoryEntries) items.resize(MaxSearchHistoryEntries);
    return items;
}
bool Preferences::addSearchHistoryEntry(const QString& query) {
    const QString entry = query.trimmed();
    if (entry.isEmpty() || !searchHistoryEnabled()) return false;
    auto items = searchHistory();
    if (!items.isEmpty() && items.front() == entry) return false;
    items.removeAll(entry);
    items.prepend(entry);
    if (items.size() > MaxSearchHistoryEntries) items.resize(MaxSearchHistoryEntries);
    writeValue("searchHistory/items", items); commit();
    return true;
}
void Preferences::clearSearchHistory() {
    removeValue("searchHistory/items"); commit();
}

void Preferences::forgetDevice(const QString& id) {
    // Keep the preference disabled, so discovery cannot re-enable a forgotten drive.
    auto preference = loadDevicePreference(id);
    preference.enabled = false;
    saveIndexedDevicePreference(preference);
}

WindowPreference Preferences::windowState() const
{
    return {
        .geometry = settings_.value("ui/windowGeometry").toByteArray(),
        .columns = settings_.value("ui/columnState").toByteArray(),
        .sortColumn = std::clamp(settings_.value("ui/lastSortColumn", defaultSortColumn()).toInt(), 0, SearchResultColumn::Count - 1),
        .sortOrder = settings_.value("ui/lastSortOrder", int(defaultSortOrder())).toInt() == int(Qt::DescendingOrder)
            ? Qt::DescendingOrder : Qt::AscendingOrder,
        .grid = settings_.value("ui/thumbnailGrid", false).toBool(),
        .thumbnailSize = settings_.value("ui/thumbnailSize", 128).toInt(),
    };
}

void Preferences::saveWindowState(const WindowPreference& state)
{
    writeValue("ui/windowGeometry", state.geometry);
    writeValue("ui/columnState", state.columns);
    writeValue("ui/lastSortColumn", state.sortColumn);
    writeValue("ui/lastSortOrder", int(state.sortOrder));
    writeValue("ui/thumbnailGrid", state.grid);
    writeValue("ui/thumbnailSize", state.thumbnailSize);
    commit();
}
