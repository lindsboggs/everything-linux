// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#ifndef KERYTHING_SEARCHRESULTCOLUMNS_H
#define KERYTHING_SEARCHRESULTCOLUMNS_H

namespace SearchResultColumn {
    enum Column : int {
        Name = 0,
        Path,
        Size,
        DateModified,
        DateCreated,
        Attributes,
        // Display-only columns derived from the indexed name. They add no index
        // cost and are not part of the index-time sort contract.
        Extension,
        Type,
        Count
    };

    static_assert(Name == 0 && Attributes == 5 && Extension == 6 && Type == 7 && Count == 8,
                  "saved header states and sort settings depend on these values");

    // Columns the search core can order by (see IndexController::searchSorted).
    constexpr bool isIndexSortable(int column) noexcept {
        return column >= Name && column <= Attributes;
    }

    // Extension and Type are new; existing users see them only when they opt in.
    constexpr bool isVisibleByDefault(int column) noexcept {
        return column != Extension && column != Type;
    }
}

#endif // KERYTHING_SEARCHRESULTCOLUMNS_H