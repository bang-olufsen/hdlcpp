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

// The library has two layers:
//
// - The core (Encoder functions, Decoder, Link) does no I/O, takes no locks, doesn't allocate and
//   doesn't block. It runs in one context (e.g. a work queue) and the caller owns all buffers.
// - Hdlcpp is a blocking read()/write() wrapper on top of the core, for a reader thread plus
//   writer threads (e.g. on Linux).

#include <algorithm>
#include <array>
#include <cerrno>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

// Settings (HDLCPP_MAX_ADDRESSES, HDLCPP_BLOCKING) and the platform hooks of the blocking wrapper
#include "HdlcppPlatform.hpp"

#if HDLCPP_BLOCKING
#include <atomic>
#include <functional>
#include <mutex>
#endif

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
//! @param write Called with each chunk: int(std::span<const uint8_t>), > 0 on success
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

enum class DecodeResult : uint8_t {
    Incomplete, // More bytes needed
    Complete, // A valid frame was decoded, see Decoder::frame()
    Invalid, // A frame with a bad FCS, too short or aborted (best effort Decoder::frame())
    Overflow, // A valid frame with a payload larger than the buffer was dropped
};

//! @brief Decodes frames byte by byte: a state machine, so no raw (escaped) data is buffered
class Decoder {
public:
    //! @param buffer Holds the payload of one frame: as large as the largest payload expected
    explicit Decoder(std::span<uint8_t> buffer)
        : m_buffer(buffer)
    {
    }

    //! @brief Feeds one received byte
    //! @return Complete when a frame ended: Decoder::frame() is valid until the next push()
    DecodeResult push(uint8_t value)
    {
        if (value == FlagSequence) {
            // A flag both ends a frame and starts the next one
            const auto result { finish() };
            start();
            return result;
        }

        if (m_state == State::Hunt)
            return DecodeResult::Incomplete;

        if (value == ControlEscape) {
            m_escaped = true;
            return DecodeResult::Incomplete;
        }

        if (m_escaped) {
            m_escaped = false;
            value ^= EscapeMask;
        }

        m_fcs = Detail::fcs16(m_fcs, value);

        if (m_state == State::Address) {
            m_frame.address = value;
            m_state = State::Control;
        } else if (m_state == State::Control) {
            m_control = value;
            m_state = State::Data;
        } else if (m_heldCount == m_held.size()) {
            // The last two bytes are the FCS: hold them back, so they never reach the payload
            if (m_size < m_buffer.size())
                m_buffer[m_size] = m_held[0];
            else
                m_overflow = true;
            m_size++;
            m_held[0] = m_held[1];
            m_held[1] = value;
        } else {
            m_held[m_heldCount++] = value;
        }

        return DecodeResult::Incomplete;
    }

    struct PushResult {
        size_t consumed;
        DecodeResult result;
    };

    //! @brief Feeds received bytes until a frame ends
    //! @return The bytes consumed (feed the rest after handling the frame) and the result
    PushResult push(std::span<const uint8_t> data)
    {
        for (size_t i = 0; i < data.size(); i++) {
            if (const auto result { push(data[i]) }; result != DecodeResult::Incomplete)
                return { i + 1, result };
        }

        return { data.size(), DecodeResult::Incomplete };
    }

    //! @brief The last frame that ended (Complete or Invalid)
    const Frame& frame() const
    {
        return m_frame;
    }

    //! @brief Drops a partially received frame and waits for the next flag
    void reset()
    {
        m_state = State::Hunt;
    }

private:
    enum class State : uint8_t {
        Hunt, // Waiting for a flag
        Address,
        Control,
        Data,
    };

    void start()
    {
        m_state = State::Address;
        m_escaped = false;
        m_overflow = false;
        m_fcs = Detail::FcsInitValue;
        m_heldCount = 0;
        m_size = 0;
    }

    DecodeResult finish()
    {
        // Back-to-back flags (an empty frame) are discarded silently, according to HDLC
        if ((m_state == State::Hunt) || (m_state == State::Address))
            return DecodeResult::Incomplete;

        m_frame.payload = {};
        if (m_state != State::Data) {
            m_frame.type = FrameType::Unknown;
            return DecodeResult::Invalid;
        }

        Detail::decodeControl(m_control, m_frame);

        // Too short, aborted (escape followed by a flag) or corrupted
        if ((m_heldCount < m_held.size()) || m_escaped || (m_fcs != Detail::FcsGoodValue))
            return DecodeResult::Invalid;

        if (m_overflow)
            return DecodeResult::Overflow;

        m_frame.payload = m_buffer.first(m_size);
        return DecodeResult::Complete;
    }

    std::span<uint8_t> m_buffer;
    Frame m_frame {};
    size_t m_size { 0 };
    uint16_t m_fcs { Detail::FcsInitValue };
    std::array<uint8_t, FcsSize> m_held {};
    uint8_t m_heldCount { 0 };
    uint8_t m_control { 0 };
    State m_state { State::Hunt };
    bool m_escaped { false };
    bool m_overflow { false };
};

//! @brief The HDLC link state (stop-and-wait ARQ): sequence numbers, ACK/NACK and duplicates
//!
//! Sequence numbers are kept per address, as the Linux FEP driver does: every address is its own
//! data link connection. Not thread safe: use it from one context.
//!
//! It tracks HDLCPP_MAX_ADDRESSES addresses (default 8, 4 bytes each). When more addresses are
//! used, the least recently added one is forgotten: its next frame can't be detected as a duplicate.
class Link {
public:
    static constexpr size_t MaxAddresses { HDLCPP_MAX_ADDRESSES };
    static_assert(MaxAddresses > 0);

    enum class Event : uint8_t {
        None, // Nothing for the caller (e.g. an unsupported or invalid frame)
        Data, // An I-frame or UI frame with data for the caller: Frame::payload
        Duplicate, // A retransmitted I-frame that was already received: ACKed again, but no data
        Acknowledged, // The outstanding I-frame was ACKed
        Rejected, // The outstanding I-frame was NACKed: retransmit it
        Lost, // The outstanding I-frame was NACKed, but it was streamed: it can't be retransmitted
    };

    //! @brief Encodes an I-frame with the next send sequence number of the address
    //! @details The frame is outstanding until receive() reports it Acknowledged, or release().
    //! Retransmit it by writing the destination again when receive() reports it Rejected.
    //! @return The encoded size, or a negative error code from <cerrno>
    int encodeInformation(Address address, std::span<const uint8_t> payload, std::span<uint8_t> destination)
    {
        return information(address, payload, Retransmission::Supported,
            [&destination](const Frame& frame) { return encode(frame, destination); });
    }

    //! @brief Streams an I-frame through a small chunk buffer, with the next send sequence number
    //! @details No retransmission: the encoded frame isn't kept, so it can't be sent again. A NACK
    //! of it is reported as Lost instead of Rejected, and a missing ACK is never reported. Use it
    //! where memory is short and the peer copes with a lost frame (e.g. an MCU to its host).
    //! @param write Called with each chunk: int(std::span<const uint8_t>), > 0 on success
    //! @return The encoded size, or a negative error code from <cerrno> or write()
    template <typename Write>
    int streamInformation(Address address, std::span<const uint8_t> payload, std::span<uint8_t> chunk, Write&& write)
    {
        return information(address, payload, Retransmission::Unsupported,
            [&chunk, &write](const Frame& frame) { return encode(frame, chunk, write); });
    }

    //! @brief Encodes a UI frame: no sequence number and never acknowledged
    //! @return The encoded size, or a negative error code from <cerrno>
    static int encodeUnnumbered(Address address, std::span<const uint8_t> payload, std::span<uint8_t> destination)
    {
        if (payload.empty())
            return -EINVAL;

        return encode({ address, FrameType::UnnumberedInformation, 0, payload }, destination);
    }

    //! @brief Streams a UI frame through a small chunk buffer
    //! @param write Called with each chunk: int(std::span<const uint8_t>), > 0 on success
    //! @return The encoded size, or a negative error code from <cerrno> or write()
    template <typename Write>
    static int streamUnnumbered(Address address, std::span<const uint8_t> payload, std::span<uint8_t> chunk, Write&& write)
    {
        if (payload.empty())
            return -EINVAL;

        return encode({ address, FrameType::UnnumberedInformation, 0, payload }, chunk, write);
    }

    //! @brief Handles a frame the Decoder ended
    //! @param write Called with the ACK/NACK to send: int(std::span<const uint8_t>)
    template <typename Write>
    Event receive(DecodeResult result, const Frame& frame, Write&& write)
    {
        if (result == DecodeResult::Invalid) {
            // Ask for a retransmission of a corrupted I-frame, instead of waiting for a timeout.
            // Its fields are not trustworthy: the sender doesn't check the N(R) of a NACK.
            if (frame.type == FrameType::Information)
                reply(frame.address, FrameType::Reject, frame.sequenceNumber, write);
            return Event::None;
        }

        if (result != DecodeResult::Complete)
            return Event::None;

        switch (frame.type) {
        case FrameType::Information: {
            // The ACK is sent for duplicates too: the previous ACK may have been lost
            auto& state { find(frame.address) };
            reply(frame.address, FrameType::ReceiveReady, Detail::nextSequenceNumber(frame.sequenceNumber), write);
            if (state.received && (state.receivedSequenceNumber == frame.sequenceNumber))
                return Event::Duplicate;

            state.received = true;
            state.receivedSequenceNumber = frame.sequenceNumber;
            return Event::Data;
        }
        case FrameType::UnnumberedInformation:
            return Event::Data;
        case FrameType::ReceiveReady:
            if (!isOutstanding(frame.address) || (frame.sequenceNumber != Detail::nextSequenceNumber(m_outstanding.sequenceNumber)))
                return Event::None;
            m_outstanding.pending = false;
            return Event::Acknowledged;
        case FrameType::Reject:
            // The N(R) of a NACK isn't checked: it may answer a corrupted frame
            if (!isOutstanding(frame.address))
                return Event::None;
            if (m_outstanding.retransmission == Retransmission::Unsupported) {
                m_outstanding.pending = false;
                return Event::Lost;
            }
            return Event::Rejected;
        case FrameType::Unknown:
            break;
        }

        return Event::None;
    }

    //! @return Whether an I-frame waits for its ACK
    bool outstanding() const
    {
        return m_outstanding.pending;
    }

    //! @brief Gives up on the outstanding I-frame (e.g. no ACK after the retries)
    void release()
    {
        m_outstanding.pending = false;
    }

private:
    struct AddressState {
        Address address { AddressBroadcast };
        uint8_t sendSequenceNumber { 0 };
        uint8_t receivedSequenceNumber { 0 };
        bool received { false };
    };

    enum class Retransmission : uint8_t {
        Supported, // Encoded into a buffer the caller can write again
        Unsupported, // Streamed: not kept
    };

    struct Outstanding {
        Address address { AddressBroadcast };
        uint8_t sequenceNumber { 0 };
        Retransmission retransmission { Retransmission::Supported };
        bool pending { false };
    };

    template <typename Encoder>
    int information(Address address, std::span<const uint8_t> payload, Retransmission retransmission, Encoder&& encoder)
    {
        if (payload.empty())
            return -EINVAL;

        auto& state { find(address) };
        const auto sequenceNumber { Detail::nextSequenceNumber(state.sendSequenceNumber) };
        const auto result { encoder(Frame { address, FrameType::Information, sequenceNumber, payload }) };
        if (result <= 0)
            return result;

        state.sendSequenceNumber = sequenceNumber;
        m_outstanding = { .address = address, .sequenceNumber = sequenceNumber, .retransmission = retransmission, .pending = true };
        return result;
    }

    AddressState& find(Address address)
    {
        const auto end { m_states.begin() + m_stateCount };
        if (const auto it { std::find_if(m_states.begin(), end, [address](const auto& state) { return state.address == address; }) }; it != end)
            return *it;

        if (m_stateCount < m_states.size()) {
            m_states[m_stateCount] = { .address = address };
            return m_states[m_stateCount++];
        }

        auto& state { m_states[m_nextEvicted] };
        m_nextEvicted = (m_nextEvicted + 1) % m_states.size();
        state = { .address = address };
        return state;
    }

    bool isOutstanding(Address address) const
    {
        return m_outstanding.pending && (m_outstanding.address == address);
    }

    template <typename Write>
    static void reply(Address address, FrameType type, uint8_t sequenceNumber, Write& write)
    {
        std::array<uint8_t, SupervisoryFrameSizeMax> buffer {};
        const auto size { encode({ address, type, sequenceNumber, {} }, buffer) };
        write(std::span<const uint8_t>(buffer).first(static_cast<size_t>(size)));
    }

    std::array<AddressState, MaxAddresses> m_states {};
    size_t m_stateCount { 0 };
    size_t m_nextEvicted { 0 };
    Outstanding m_outstanding {};
};

#if HDLCPP_BLOCKING
using TransportRead = std::function<int(std::span<uint8_t> buffer)>;
using TransportWrite = std::function<int(std::span<const uint8_t> buffer)>;

struct ReadResponse {
    int size;
    Address address;
};

//! @brief Blocking read()/write() on top of the core, for one reader thread and writer threads
//!
//! read() is expected to run continuously in one thread, as it receives the ACKs write() waits
//! for. One mutex guards the link state and the transport writes, and is never held while waiting.
class Hdlcpp {
public:
    //! @param read Reads from the transport layer (e.g. UART), may block
    //! @param write Writes to the transport layer (e.g. UART)
    //! @param readBuffer Holds the payload of a received frame: the largest payload expected
    //! @param writeBuffer Holds an encoded frame: encodedSizeMax() of the largest payload sent
    //! @param writeTimeout The time in milliseconds to wait for an ACK/NACK, 0 to not wait
    //! @param writeRetries The number of retransmissions after a timeout or NACK
    Hdlcpp(TransportRead read, TransportWrite write, std::span<uint8_t> readBuffer, std::span<uint8_t> writeBuffer,
        uint16_t writeTimeout = 100, uint8_t writeRetries = 1)
        : m_transportRead(std::move(read))
        , m_transportWrite(std::move(write))
        , m_decoder(readBuffer)
        , m_writeBuffer(writeBuffer)
        , m_writeTimeout(writeTimeout)
        , m_writeRetries(writeRetries)
    {
    }

    virtual ~Hdlcpp() = default;

    //! @brief Reads the payload of the next I-frame or UI frame, handling the ACKs/NACKs on the way
    //! @param buffer Receives the payload
    //! @return The payload size and address. 0 for a duplicate or when closed after an ACK/NACK,
    //! otherwise a negative error code from <cerrno> (from the transport, or -ENOMSG, -EIO and
    //! -EMSGSIZE when closed).
    virtual ReadResponse read(std::span<uint8_t> buffer)
    {
        int result { -ENOMSG };

        if (buffer.empty())
            return { -EINVAL, AddressBroadcast };

        do {
            // Decode what is left from the last transport read, then read the transport once
            bool transportRead { false };
            for (;;) {
                if (m_pending.empty()) {
                    if (transportRead)
                        break;
                    const auto size { m_transportRead(m_readChunk) };
                    if (size <= 0)
                        return { size, AddressBroadcast };
                    m_pending = std::span<const uint8_t>(m_readChunk).first(static_cast<size_t>(size));
                    transportRead = true;
                }

                const auto [consumed, decodeResult] { m_decoder.push(m_pending) };
                m_pending = m_pending.subspan(consumed);
                if (decodeResult == DecodeResult::Incomplete) {
                    result = -ENOMSG;
                    continue;
                }

                const auto& frame { m_decoder.frame() };
                result = (decodeResult == DecodeResult::Invalid) ? -EIO : (decodeResult == DecodeResult::Overflow) ? -EMSGSIZE
                                                                                                                   : 0;

                switch (const auto event { receive(decodeResult, frame) }) {
                case Event::Data:
                    if (frame.payload.size() > buffer.size()) {
                        result = -EMSGSIZE;
                        break;
                    }
                    std::copy(frame.payload.begin(), frame.payload.end(), buffer.begin());
                    return { static_cast<int>(frame.payload.size()), frame.address };
                case Event::Duplicate:
                    return { 0, frame.address };
                case Event::Acknowledged:
                case Event::Rejected:
                    m_writeEvent = event;
                    break;
                case Event::None:
                case Event::Lost: // Never: the wrapper doesn't stream
                    break;
                }
                break;
            }
        } while (!m_stopped);

        return { result, m_decoder.frame().address };
    }

    //! @brief Writes data in an I-frame and waits for its ACK (thread safe)
    //! @param address Address of the receiver
    //! @param buffer Buffer storing the data to be sent
    //! @return The number of bytes sent if positive or an error code from <cerrno>
    virtual int write(Address address, std::span<const uint8_t> buffer)
    {
        if (buffer.empty())
            return -EINVAL;

        // Stop-and-wait: one I-frame at a time, so wait for a write in another thread first
        int size {};
        for (;;) {
            {
                std::lock_guard lock(m_mutex);
                if (!m_writing) {
                    size = m_link.encodeInformation(address, buffer, m_writeBuffer);
                    if (size < 0)
                        return size;
                    m_writing = true;
                    m_writeEvent = Event::None;
                    break;
                }
            }
            sleepMilliseconds(1);
        }

        const auto encoded { std::span<const uint8_t>(m_writeBuffer).first(static_cast<size_t>(size)) };
        int result { -ETIME };
        for (uint8_t tries = 0; tries <= m_writeRetries; tries++) {
            if (const auto written { transportWrite(encoded) }; written <= 0) {
                result = written;
                break;
            }

            if (m_writeTimeout == 0) {
                result = static_cast<int>(buffer.size());
                break;
            }

            if (const auto event { waitForWriteEvent() }; event == Event::Acknowledged) {
                result = static_cast<int>(buffer.size());
                break;
            }
        }

        std::lock_guard lock(m_mutex);
        m_link.release();
        m_writing = false;
        return result;
    }

    //! @brief Writes data in an unnumbered information (UI) frame (thread safe)
    //! @details The receiver doesn't acknowledge UI frames, so this returns once the frame
    //! is written to the transport. Use it on links where the transport confirms delivery.
    //! @param address Address of the receiver
    //! @param buffer Buffer storing the data to be sent
    //! @return The number of bytes sent if positive or an error code from <cerrno>
    virtual int writeUnnumbered(Address address, std::span<const uint8_t> buffer)
    {
        // Encoded on the stack would need the largest frame size there: wait for the buffer
        // instead (UI frames are short-lived, written without waiting for an ACK)
        for (;;) {
            {
                std::lock_guard lock(m_mutex);
                if (!m_writing) {
                    const auto size { Link::encodeUnnumbered(address, buffer, m_writeBuffer) };
                    if (size < 0)
                        return size;
                    const auto written { m_transportWrite(std::span<const uint8_t>(m_writeBuffer).first(static_cast<size_t>(size))) };
                    return written <= 0 ? written : static_cast<int>(buffer.size());
                }
            }
            sleepMilliseconds(1);
        }
    }

    //! @brief Makes read() return after the frame it decodes
    virtual void close()
    {
        m_stopped = true;
    }

protected:
    using Event = Link::Event;

    Event receive(DecodeResult result, const Frame& frame)
    {
        std::lock_guard lock(m_mutex);
        return m_link.receive(result, frame, m_transportWrite);
    }

    int transportWrite(std::span<const uint8_t> data)
    {
        std::lock_guard lock(m_mutex);
        return m_transportWrite(data);
    }

    Event waitForWriteEvent()
    {
        for (uint16_t i = 0; i < m_writeTimeout; i++) {
            if (const auto event { m_writeEvent.exchange(Event::None) }; event != Event::None)
                return event;
            sleepMilliseconds(1);
        }

        return Event::None;
    }

    // Read buffer of the transport: the decoder needs no more, it keeps its state between reads
    static constexpr size_t ReadChunkSize { 32 };

    Mutex m_mutex;
    TransportRead m_transportRead;
    TransportWrite m_transportWrite;
    Decoder m_decoder;
    Link m_link;
    std::span<uint8_t> m_writeBuffer;
    std::array<uint8_t, ReadChunkSize> m_readChunk {};
    std::span<const uint8_t> m_pending {};
    uint16_t m_writeTimeout;
    uint8_t m_writeRetries;
    bool m_writing { false };
    std::atomic<Event> m_writeEvent { Event::None };
    std::atomic<bool> m_stopped { false };
};

#endif // HDLCPP_BLOCKING

} // namespace Hdlcpp
