// The MIT License (MIT)

// Copyright (c) 2020 Bang & Olufsen a/s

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

// Frame types, the wire format constants and the FCS.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Hdlcpp {

using Address = uint8_t;
inline constexpr Address AddressBroadcast { 0xff };

// For details see: https://en.wikipedia.org/wiki/High-Level_Data_Link_Control#Structure
enum class FrameType : uint8_t {
    Unknown, // A frame type that isn't supported (e.g. RNR, SREJ or a U-frame other than UI)
    Information, // I-frame: data, acknowledged by the receiver
    ReceiveReady, // S-frame RR: ACK
    Reject, // S-frame REJ: NACK
    UnnumberedInformation, // U-frame UI: data, not acknowledged (RFC 1662)
};

struct Frame {
    Address address { AddressBroadcast };
    FrameType type { FrameType::Unknown };
    // N(S) of an I-frame, N(R) of an S-frame, unused for UI
    uint8_t sequenceNumber { 0 };
    std::span<const uint8_t> payload {};
};

inline constexpr uint8_t FlagSequence { 0x7e };
inline constexpr uint8_t ControlEscape { 0x7d };
inline constexpr uint8_t EscapeMask { 0x20 };
inline constexpr size_t FcsSize { sizeof(uint16_t) };

//! @return The worst case (every byte escaped) size of an encoded frame with the given payload size
constexpr size_t encodedSizeMax(size_t payloadSize)
{
    // Flag, then address, control, payload and FCS (each byte possibly escaped), then flag
    return 1 + 2 * (1 + 1 + payloadSize + FcsSize) + 1;
}

//! The size of an encoded S-frame (no payload), so ACKs and NACKs fit on the stack
inline constexpr size_t SupervisoryFrameSizeMax { encodedSizeMax(0) };

namespace Detail {

inline constexpr uint16_t FcsInitValue { 0xffff };
inline constexpr uint16_t FcsGoodValue { 0xf0b8 };
inline constexpr uint8_t SequenceNumberMask { 0x07 };

// Control field bits, 8 bit format
inline constexpr uint8_t ControlSFrameBit { 0 };
inline constexpr uint8_t ControlSendSequenceNumberBit { 1 };
inline constexpr uint8_t ControlSFrameTypeBit { 2 };
inline constexpr uint8_t ControlPollBit { 4 };
inline constexpr uint8_t ControlReceiveSequenceNumberBit { 5 };
inline constexpr uint8_t ControlUFrameMask { 0x03 };
inline constexpr uint8_t ControlUnnumberedInformation { 0x03 };
inline constexpr uint8_t SFrameTypeReceiveReady { 0 };
inline constexpr uint8_t SFrameTypeReject { 2 };

// FCS-16 (CRC-16/X-25, RFC 1662), computed a nibble at a time: a 32 byte table instead of 512
inline constexpr auto FcsTable { [] {
    std::array<uint16_t, 16> table {};
    for (size_t i = 0; i < table.size(); i++) {
        auto value { static_cast<uint16_t>(i) };
        for (int bit = 0; bit < 4; bit++)
            value = (value & 1) ? static_cast<uint16_t>((value >> 1) ^ 0x8408) : static_cast<uint16_t>(value >> 1);
        table[i] = value;
    }
    return table;
}() };

constexpr uint16_t fcs16(uint16_t fcs, uint8_t value)
{
    fcs = (fcs >> 4) ^ FcsTable[(fcs ^ value) & 0x0f];
    return (fcs >> 4) ^ FcsTable[(fcs ^ (value >> 4)) & 0x0f];
}

constexpr uint8_t nextSequenceNumber(uint8_t value)
{
    return (value + 1) & SequenceNumberMask;
}

constexpr uint8_t encodeControl(FrameType type, uint8_t sequenceNumber)
{
    sequenceNumber &= SequenceNumberMask;

    switch (type) {
    case FrameType::Information:
        // Poll bit set, as the receiver must answer with an ACK or NACK
        return (sequenceNumber << ControlSendSequenceNumberBit) | (1 << ControlPollBit);
    case FrameType::ReceiveReady:
        return (sequenceNumber << ControlReceiveSequenceNumberBit) | (SFrameTypeReceiveReady << ControlSFrameTypeBit) | (1 << ControlSFrameBit);
    case FrameType::Reject:
        return (sequenceNumber << ControlReceiveSequenceNumberBit) | (SFrameTypeReject << ControlSFrameTypeBit) | (1 << ControlSFrameBit);
    case FrameType::UnnumberedInformation:
    case FrameType::Unknown:
        break;
    }

    return ControlUnnumberedInformation;
}

constexpr void decodeControl(uint8_t control, Frame& frame)
{
    if ((control & ControlUFrameMask) == ControlUFrameMask) {
        // U-frame, of which only UI is supported (with or without the Poll bit)
        const bool ui { (control & ~(1 << ControlPollBit)) == ControlUnnumberedInformation };
        frame.type = ui ? FrameType::UnnumberedInformation : FrameType::Unknown;
        frame.sequenceNumber = 0;
    } else if (control & (1 << ControlSFrameBit)) {
        // RNR and SREJ are not supported: like REJ they ask for a retransmission
        const bool rr { ((control >> ControlSFrameTypeBit) & 0x3) == SFrameTypeReceiveReady };
        frame.type = rr ? FrameType::ReceiveReady : FrameType::Reject;
        frame.sequenceNumber = (control >> ControlReceiveSequenceNumberBit) & SequenceNumberMask;
    } else {
        // I-frame. Its N(R) is not used: every I-frame is acknowledged by an S-frame.
        frame.type = FrameType::Information;
        frame.sequenceNumber = (control >> ControlSendSequenceNumberBit) & SequenceNumberMask;
    }
}

} // namespace Detail

} // namespace Hdlcpp
