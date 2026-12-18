// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#include "SocketFramer.h"

void SocketFramer::append(const QByteArray& data)
{
    // After a malformed header the stream has no frame boundary left.
    if (!malformed_) {
        buffer_.append(data);
    }
}

SocketFramer::TakeResult SocketFramer::take(Protocol::MessageFrame& frame)
{
    if (malformed_) {
        return TakeResult::Malformed;
    }

    switch (Protocol::parseFrameAt(buffer_, offset_, frame, maxPayloadSize_)) {
    case Protocol::FrameParseResult::Frame:
        // Drop the consumed prefix lazily, so a burst of frames stays linear.
        if (offset_ == buffer_.size()) {
            buffer_.clear();
            offset_ = 0;
        }
        return TakeResult::Frame;
    case Protocol::FrameParseResult::Incomplete:
        if (offset_ > 0) {
            buffer_.remove(0, offset_);
            offset_ = 0;
        }
        return TakeResult::NeedMoreData;
    case Protocol::FrameParseResult::Malformed:
        break;
    }

    malformed_ = true;
    buffer_.clear();
    offset_ = 0;
    return TakeResult::Malformed;
}

bool SocketFramer::tryTake(Protocol::MessageFrame& frame)
{
    return take(frame) == TakeResult::Frame;
}

bool SocketFramer::hasBufferedData() const
{
    return offset_ < buffer_.size();
}
