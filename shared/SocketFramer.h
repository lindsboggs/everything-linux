// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#ifndef KERYTHING_SOCKETFRAMER_H
#define KERYTHING_SOCKETFRAMER_H

#include <QtCore/QByteArray>

#include "Protocol.h"

// Splits a byte stream into protocol frames. A malformed header (bad magic,
// other protocol version, oversized payload) can never become a frame by
// waiting for more bytes, so it latches an error instead of stalling: the
// owner must drop the connection.
class SocketFramer {
public:
    enum class TakeResult {
        NeedMoreData,
        Frame,
        Malformed
    };

    explicit SocketFramer(quint32 maxPayloadSize = Protocol::MaxPayloadSize)
        : maxPayloadSize_(maxPayloadSize) {}

    void append(const QByteArray& data);
    TakeResult take(Protocol::MessageFrame& frame);
    // Compatibility: true only for a parsed frame. Check isMalformed() after false.
    bool tryTake(Protocol::MessageFrame& frame);
    [[nodiscard]] bool hasBufferedData() const;
    [[nodiscard]] bool isMalformed() const { return malformed_; }

private:
    QByteArray buffer_;
    qsizetype offset_ = 0; // start of the first unconsumed frame
    quint32 maxPayloadSize_ = Protocol::MaxPayloadSize;
    bool malformed_ = false;
};

#endif //KERYTHING_SOCKETFRAMER_H
