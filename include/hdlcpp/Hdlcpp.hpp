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

// hdlcpp: HDLC framing for embedded communication.
//
// - Hdlcpp::Hdlcpp (this header): non-blocking. Frames are encoded and written through a chunk
//   buffer, and an I-frame that isn't acknowledged is Lost: the caller sends it again with resend().
// - Hdlcpp::Blocking (opt in: #include <hdlcpp/Blocking.hpp>): read()/write() on top of it, for a
//   reader thread and writer threads. write() retransmits on its own.
//
// encode() and Decoder, which both are built on, can also be used on their own.

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <span>

#include <hdlcpp/core/Decoder.hpp>
#include <hdlcpp/core/Encode.hpp>
#include <hdlcpp/core/Frame.hpp>

namespace Hdlcpp {

enum class Event : uint8_t {
    None, // Nothing for the caller: no frame ended yet, or e.g. an ACK of nothing outstanding
    Data, // An I-frame or UI frame with data: Hdlcpp::frame().payload
    Duplicate, // A retransmitted I-frame that was already received: ACKed again, but no data
    Acknowledged, // The outstanding I-frame was ACKed
    Lost, // The outstanding I-frame was NACKed or timed out: resend() it, or give up
    Invalid, // A frame with a bad FCS, too short or aborted was dropped (an I-frame is NACKed)
    Overflow, // A frame with a payload larger than the read buffer was dropped
};

//! @brief Compile-time settings of an Hdlcpp or Blocking, passed as its template argument:
//!
//!     constexpr Hdlcpp::Config config { .addresses = Hdlcpp::addresses(0x01, 0x02), .retries = 1 };
//!     Hdlcpp::Hdlcpp<config> hdlcpp { readBuffer, chunk };
//!
//! Another Config is another type, so a mismatch between translation units is a compile or link
//! error instead of an ODR violation.
template <size_t N>
struct Config {
    //! The addresses frames are sent to and received from. Every address is its own data link
    //! connection with its own sequence numbers (4 bytes each). Frames from other addresses are
    //! ignored, and sending to them fails.
    std::array<Address, N> addresses;
    //! The resend() calls of an I-frame before it fails with -ETIME
    uint8_t retries;
};

template <size_t N>
Config(std::array<Address, N>, uint8_t) -> Config<N>;

//! @return The given addresses, for a Config
template <typename... Addresses>
constexpr std::array<Address, sizeof...(Addresses)> addresses(Addresses... list)
{
    return { static_cast<Address>(list)... };
}

//! @return The addresses First to Last, both included, for a Config
template <Address First, Address Last>
constexpr auto addressRange()
{
    static_assert(First <= Last, "First must not be after Last");
    std::array<Address, Last - First + 1> range {};
    std::iota(range.begin(), range.end(), First);
    return range;
}

//! @brief Non-blocking HDLC: sends I-frames and UI frames, and decodes and handles received bytes
//!
//! Stop-and-wait: one I-frame at a time waits for its ACK. Frames are encoded and written through
//! a chunk buffer, and not kept. So when the outstanding I-frame is NACKed or times out it is Lost,
//! and the caller sends it again with resend() and the same payload (the caller owns the payload,
//! e.g. a message queue, until it is Acknowledged or given up).
//!
//! It does no I/O of its own, takes no locks, doesn't allocate and doesn't block: every
//! function that sends something takes a write function, int(std::span<const uint8_t>) returning
//! > 0 once all bytes are written. Use it from one context (e.g. a work queue), or guard it with a
//! lock.
//!
//! Sequence numbers are modulo 8 and there is no link reset: a new I-frame with the same N(S) as
//! the last one received on its address is taken as a duplicate, ACKed and not delivered. That
//! happens when the sender restarts, or gave up on 7 (or 15, ...) I-frames in a row. Applications
//! that must not lose data resynchronise both ends after a restart or a failed send.
//!
//! @tparam Configuration The compile-time settings, see Config
template <Config Configuration>
class Hdlcpp {
public:
    //! @return Whether frames can be sent to and received from the address, see Config
    static constexpr bool isListed(Address address)
    {
        return std::ranges::find(Configuration.addresses, address) != Configuration.addresses.end();
    }

    static_assert(!Configuration.addresses.empty(), "List at least one address");
    static_assert(
        [] {
            auto addresses { Configuration.addresses };
            std::ranges::sort(addresses);
            return std::ranges::adjacent_find(addresses) == addresses.end();
        }(),
        "List each address once");

    //! @param readBuffer Holds the payload of a received frame: as large as the largest payload
    //! expected. Must outlive the Hdlcpp.
    //! @param chunk Buffer frames are encoded and written through: write() is called each time it
    //! is full. Small (e.g. 16 or 64 bytes) to save RAM, or encodedSizeMax() of the largest payload
    //! to write each frame in one call. Must outlive the Hdlcpp.
    Hdlcpp(std::span<uint8_t> readBuffer, std::span<uint8_t> chunk)
        : m_decoder(readBuffer)
        , m_chunk(chunk)
    {
    }

    //! @brief Sends an I-frame with the next send sequence number of the address
    //! @details The frame is outstanding until receive() reports it Acknowledged or Lost, or
    //! timeout(). Sending the next I-frame before that gives up on it (it is never reported).
    //! @param write Called with each chunk: int(std::span<const uint8_t>), > 0 once all is written
    //! @return The encoded size, or a negative error code from <cerrno> (-EINVAL for no payload or
    //! an address that isn't listed) or the result of the first failed write() (then the frame is
    //! unfinished: the receiver drops it at the next flag)
    template <typename Write>
    int send(Address address, std::span<const uint8_t> payload, Write&& write)
    {
        auto* state { find(address) };
        if (payload.empty() || !state)
            return -EINVAL;

        const auto sequenceNumber { Detail::nextSequenceNumber(state->sendSequenceNumber) };
        const auto result { encode({ address, FrameType::Information, sequenceNumber, payload }, m_chunk, write) };
        if (result <= 0)
            return result;

        state->sendSequenceNumber = sequenceNumber;
        m_outstanding = { .address = address, .sequenceNumber = sequenceNumber, .pending = true, .sent = true };
        m_tries = 0;
        return result;
    }

    //! @brief Sends the last I-frame again with its sequence number, e.g. after it was Lost
    //! @details Pass the same payload as to send(). It is outstanding again, and a receiver that
    //! got it before takes it as a duplicate.
    //! @param write Called with each chunk: int(std::span<const uint8_t>), > 0 once all is written
    //! @return The encoded size, or a negative error code from <cerrno> (-EINVAL for no payload or
    //! when no I-frame was sent yet, -ETIME when the retries are used: the I-frame is released) or
    //! the result of the first failed write()
    template <typename Write>
    int resend(std::span<const uint8_t> payload, Write&& write)
    {
        if (payload.empty() || !m_outstanding.sent)
            return -EINVAL;
        if (m_tries >= Configuration.retries) {
            release();
            return -ETIME;
        }

        m_tries++;
        const auto result { encode({ m_outstanding.address, FrameType::Information, m_outstanding.sequenceNumber, payload }, m_chunk, write) };
        if (result > 0)
            m_outstanding.pending = true;
        return result;
    }

    //! @brief Sends a UI frame: no sequence number and never acknowledged
    //! @return The encoded size, or a negative error code from <cerrno> (-EINVAL for no payload or
    //! an address that isn't listed) or write()
    template <typename Write>
    int sendUnnumbered(Address address, std::span<const uint8_t> payload, Write&& write)
    {
        if (payload.empty() || !isListed(address))
            return -EINVAL;

        return encode({ address, FrameType::UnnumberedInformation, 0, payload }, m_chunk, write);
    }

    //! @brief Decodes received bytes up to the end of the next frame, sends its ACK/NACK and tells
    //! what it was. Call it until bytes is empty.
    //! @param bytes The received bytes: what was decoded is removed from the front
    //! @param write Called with the ACK/NACK to send: int(std::span<const uint8_t>)
    //! @return The event of the frame that ended, or None when bytes ran out first
    template <typename Write>
    Event receive(std::span<const uint8_t>& bytes, Write&& write)
    {
        const auto [consumed, result] { m_decoder.push(bytes) };
        bytes = bytes.subspan(consumed);
        const auto& frame { m_decoder.frame() };

        if (result == DecodeResult::Invalid) {
            // Ask for a retransmission of a corrupted I-frame, instead of waiting for a timeout.
            // Its fields are not trustworthy: the sender doesn't check the N(R) of a NACK.
            if ((frame.type == FrameType::Information) && isListed(frame.address))
                reply(frame.address, FrameType::Reject, frame.sequenceNumber, write);
            return Event::Invalid;
        }

        // Its FCS is valid, so the address can be trusted
        if (result == DecodeResult::Overflow)
            return isListed(frame.address) ? Event::Overflow : Event::None;
        if (result != DecodeResult::Complete)
            return Event::None;
        // A frame for another station
        auto* state { find(frame.address) };
        if (!state)
            return Event::None;

        switch (frame.type) {
        case FrameType::Information: {
            // The ACK is sent for duplicates too: the previous ACK may have been lost
            reply(frame.address, FrameType::ReceiveReady, Detail::nextSequenceNumber(frame.sequenceNumber), write);
            if (state->received && (state->receivedSequenceNumber == frame.sequenceNumber))
                return Event::Duplicate;

            state->received = true;
            state->receivedSequenceNumber = frame.sequenceNumber;
            return Event::Data;
        }
        case FrameType::UnnumberedInformation:
            return Event::Data;
        case FrameType::ReceiveReady:
            if (!isOutstanding(frame.address) || (frame.sequenceNumber != Detail::nextSequenceNumber(m_outstanding.sequenceNumber)))
                return Event::None;
            release();
            return Event::Acknowledged;
        case FrameType::Reject:
            // The N(R) of a NACK isn't checked: it may answer a corrupted frame
            if (!isOutstanding(frame.address))
                return Event::None;
            release();
            return Event::Lost;
        case FrameType::Unknown:
            break;
        }

        return Event::None;
    }

    //! @brief Call when the outstanding I-frame wasn't ACKed in time (the Hdlcpp keeps no time)
    //! @return Lost when an I-frame was outstanding (it no longer is), otherwise None
    Event timeout()
    {
        if (!outstanding())
            return Event::None;

        release();
        return Event::Lost;
    }

    //! @return The last frame received: its payload is valid until the next receive()
    const Frame& frame() const
    {
        return m_decoder.frame();
    }

    //! @brief Drops a partly received frame, e.g. after the transport was reset
    void resetReceiver()
    {
        m_decoder.reset();
    }

    //! @return Whether an I-frame waits for its ACK
    bool outstanding() const
    {
        return m_outstanding.pending;
    }

    //! @brief Gives up on the outstanding I-frame: a late ACK or NACK of it is ignored
    void release()
    {
        m_outstanding.pending = false;
    }

private:
    struct AddressState {
        uint8_t sendSequenceNumber { 0 };
        uint8_t receivedSequenceNumber { 0 };
        bool received { false };
    };

    struct Outstanding {
        Address address { AddressBroadcast };
        uint8_t sequenceNumber { 0 };
        bool pending { false };
        bool sent { false }; // An I-frame was sent: address and sequence number are of the last one
    };

    //! @return The state of a listed address, nullptr for another one
    AddressState* find(Address address)
    {
        const auto& addresses { Configuration.addresses };
        const auto it { std::ranges::find(addresses, address) };
        return (it == addresses.end()) ? nullptr : &m_states[static_cast<size_t>(it - addresses.begin())];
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

    Decoder m_decoder;
    std::span<uint8_t> m_chunk;
    std::array<AddressState, Configuration.addresses.size()> m_states {};
    Outstanding m_outstanding {};
    uint8_t m_tries { 0 };
};

} // namespace Hdlcpp
