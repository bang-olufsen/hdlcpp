// The MIT License (MIT)

// Copyright (c) 2026 Bang & Olufsen a/s

// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:

// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.

// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#pragma once

// Encoding frames: byte by byte, into a buffer or through a small chunk.

#include <algorithm>
#include <cerrno>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

#include <hdlcpp/core/Frame.hpp>

namespace Hdlcpp {

//! @brief Encodes a frame byte by byte, e.g. straight into a transport FIFO
//! @param output Called with every byte of the encoded frame: void(uint8_t)
template <typename Output>
    requires std::invocable<Output, uint8_t>
constexpr void encode(const Frame& frame, Output&& output)
{
    uint16_t fcs { Detail::FcsInitValue };

    const auto escaped = [&output](uint8_t value) {
        if ((value == FlagSequence) || (value == ControlEscape)) {
            output(ControlEscape);
            value ^= EscapeMask;
        }
        output(value);
    };
    const auto field = [&fcs, &escaped](uint8_t value) {
        fcs = Detail::fcs16(fcs, value);
        escaped(value);
    };

    output(FlagSequence);
    field(frame.address);
    field(Detail::encodeControl(frame.type, frame.sequenceNumber));
    for (const auto byte : frame.payload)
        field(byte);

    // The FCS is sent inverted, least significant byte first
    fcs ^= 0xffff;
    escaped(fcs & 0xff);
    escaped(fcs >> 8);
    output(FlagSequence);
}

//! @brief Encodes a frame into a buffer
//! @return The encoded size, or -EMSGSIZE if it doesn't fit (see encodedSizeMax())
inline int encode(const Frame& frame, std::span<uint8_t> destination)
{
    size_t size { 0 };
    encode(frame, [&](uint8_t value) {
        if (size < destination.size())
            destination[size] = value;
        size++;
    });

    return size <= destination.size() ? static_cast<int>(size) : -EMSGSIZE;
}

//! @brief Encodes a frame through a small buffer, e.g. on the stack instead of a whole frame
//! @param chunk Scratch buffer: write() is called each time it is full, and with the rest at the end
//! @param write Called with each chunk: int(std::span<const uint8_t>), > 0 once all its bytes are
//! written
//! @return The encoded size, the result of the first failed write() (<= 0), or -EINVAL for an
//! empty chunk. A failed write leaves the frame unfinished: the receiver drops it at the next flag.
template <typename Write>
int encode(const Frame& frame, std::span<uint8_t> chunk, Write&& write)
{
    if (chunk.empty())
        return -EINVAL;

    size_t used { 0 };
    size_t size { 0 };
    int error { 1 };
    const auto flush = [&] {
        if ((used > 0) && (error > 0)) {
            if (const auto result { write(std::span<const uint8_t>(chunk.first(used))) }; result <= 0)
                error = result;
        }
        used = 0;
    };

    encode(frame, [&](uint8_t value) {
        if (error <= 0)
            return;
        chunk[used++] = value;
        size++;
        if (used == chunk.size())
            flush();
    });
    flush();

    return (error <= 0) ? error : static_cast<int>(size);
}

} // namespace Hdlcpp
