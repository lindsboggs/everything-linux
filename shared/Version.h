// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-25 for Everything for Linux: package version in About and --version.

#ifndef KERYTHING_VERSION_H
#define KERYTHING_VERSION_H

// The installed package's version (pkgver-pkgrel). CMake passes it from
// EVERYTHING_PACKAGE_VERSION; PKGBUILD sets that to its own pkgver-pkgrel.
#ifndef EVERYTHING_PACKAGE_VERSION
#define EVERYTHING_PACKAGE_VERSION "0.5.0-8"
#endif

// The upstream Kerything release this fork is based on.
#define KERYTHING_UPSTREAM_VERSION "2.9.0"

namespace KerythingVersion {
    inline constexpr auto Version = KERYTHING_UPSTREAM_VERSION;
    inline constexpr auto ReleaseDate = "2026-10-27";
    inline constexpr auto PackageVersion = EVERYTHING_PACKAGE_VERSION;
    // Shown by `everything --version` and Help > About.
    inline constexpr auto DisplayVersion =
        EVERYTHING_PACKAGE_VERSION " (based on Kerything " KERYTHING_UPSTREAM_VERSION ")";
}

#endif // KERYTHING_VERSION_H
