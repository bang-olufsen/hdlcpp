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

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>

#include <hdlcpp/core/Decoder.hpp>
#include <hdlcpp/core/Encode.hpp>
#include <hdlcpp/core/Frame.hpp>
#include <hdlcpp/platform/Platform.hpp>

namespace Hdlcpp {

//! @brief How a Link sends I-frames, and so what it can do when one isn't acknowledged
enum class Mode : uint8_t {
    Chunked, // Encoded through a small chunk buffer and not kept: no retransmission
    Buffered, // Encoded into a write buffer and kept: retransmitted after a NACK or timeout
};

namespace Detail {

//! @brief What Link<Chunked> and Link<Buffered> share: sequence numbers per address, ACKs/NACKs
//! of received frames, duplicates and the outstanding I-frame (stop-and-wait ARQ)
template <size_t Addresses>
class LinkState {
public:
    //! The addresses sequence numbers are kept for (4 bytes each)
    static constexpr size_t MaxAddresses { Addresses };
    static_assert((MaxAddresses > 0) && (MaxAddresses <= 256), "An address is 8 bits");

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

protected:
    enum class Received : uint8_t {
        None,
        Data,
        Duplicate,
        Acknowledged,
        Rejected,
    };

    template <typename Write>
    Received receiveFrame(DecodeResult result, const Frame& frame, Write& write)
    {
        if (result == DecodeResult::Invalid) {
            // Ask for a retransmission of a corrupted I-frame, instead of waiting for a timeout.
            // Its fields are not trustworthy: the sender doesn't check the N(R) of a NACK.
            if (frame.type == FrameType::Information)
                reply(frame.address, FrameType::Reject, frame.sequenceNumber, write);
            return Received::None;
        }

        if (result != DecodeResult::Complete)
            return Received::None;

        switch (frame.type) {
        case FrameType::Information: {
            // The ACK is sent for duplicates too: the previous ACK may have been lost
            auto& state { find(frame.address) };
            reply(frame.address, FrameType::ReceiveReady, nextSequenceNumber(frame.sequenceNumber), write);
            if (state.received && (state.receivedSequenceNumber == frame.sequenceNumber))
                return Received::Duplicate;

            state.received = true;
            state.receivedSequenceNumber = frame.sequenceNumber;
            return Received::Data;
        }
        case FrameType::UnnumberedInformation:
            return Received::Data;
        case FrameType::ReceiveReady:
            if (!isOutstanding(frame.address) || (frame.sequenceNumber != nextSequenceNumber(m_outstanding.sequenceNumber)))
                return Received::None;
            m_outstanding.pending = false;
            return Received::Acknowledged;
        case FrameType::Reject:
            // The N(R) of a NACK isn't checked: it may answer a corrupted frame
            return isOutstanding(frame.address) ? Received::Rejected : Received::None;
        case FrameType::Unknown:
            break;
        }

        return Received::None;
    }

    //! @brief Sends an I-frame with the next send sequence number of the address
    //! @param send Encodes and writes the frame: int(const Frame&), > 0 on success
    //! @return The result of send(): the sequence number is only used, and the frame only
    //! outstanding, when it succeeded
    template <typename Send>
    int information(Address address, std::span<const uint8_t> payload, Send&& send)
    {
        if (payload.empty())
            return -EINVAL;

        auto& state { find(address) };
        const auto sequenceNumber { nextSequenceNumber(state.sendSequenceNumber) };
        const auto result { send(Frame { address, FrameType::Information, sequenceNumber, payload }) };
        if (result <= 0)
            return result;

        state.sendSequenceNumber = sequenceNumber;
        m_outstanding = { .address = address, .sequenceNumber = sequenceNumber, .pending = true, .sent = true };
        return result;
    }

    //! @brief Sends the last I-frame again, with its sequence number: outstanding again on success
    //! @param payload The payload it was sent with, as it isn't kept
    //! @param send Encodes and writes the frame: int(const Frame&), > 0 on success
    //! @return The result of send(), or -EINVAL for no payload or when no I-frame was sent yet
    template <typename Send>
    int resendInformation(std::span<const uint8_t> payload, Send&& send)
    {
        if (payload.empty() || !m_outstanding.sent)
            return -EINVAL;

        const auto result { send(Frame { m_outstanding.address, FrameType::Information, m_outstanding.sequenceNumber, payload }) };
        if (result > 0)
            m_outstanding.pending = true;
        return result;
    }

    static Frame unnumbered(Address address, std::span<const uint8_t> payload)
    {
        return { address, FrameType::UnnumberedInformation, 0, payload };
    }

private:
    struct AddressState {
        Address address { AddressBroadcast };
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

    AddressState& find(Address address)
    {
        const auto end { m_states.begin() + m_stateCount };
        if (const auto it { std::find_if(m_states.begin(), end, [address](const auto& state) { return state.address == address; }) }; it != end)
            return *it;

        if (m_stateCount < m_states.size()) {
            m_states[m_stateCount] = { .address = address };
            return m_states[m_stateCount++];
        }

        // Forget the least recently added address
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

} // namespace Detail

//! @brief The HDLC link: sends I-frames and UI frames, and handles the frames a Decoder ended
//!
//! A Link does no I/O of its own, takes no locks, doesn't allocate and doesn't block: every
//! function that sends something takes a write function, int(std::span<const uint8_t>) returning
//! > 0 on success. Use it from one context (e.g. a work queue), or guard it with a lock.
//!
//! @tparam LinkMode Mode::Chunked or Mode::Buffered, see Link<Mode::Chunked> and Link<Mode::Buffered>
//! @tparam MaxAddresses The addresses sequence numbers are kept for: every address is its own data
//! link connection. When more are used, the least recently added one is forgotten (its next frame
//! can't be detected as a duplicate). Defaults to HDLCPP_MAX_ADDRESSES (CONFIG_HDLCPP_MAX_ADDRESSES).
template <Mode LinkMode, size_t MaxAddresses = HDLCPP_MAX_ADDRESSES>
class Link;

//! @brief A link without a write buffer: frames are encoded through a small chunk, and an I-frame
//! that isn't acknowledged is Lost, as the Link can't retransmit it on its own
//!
//! For where memory is short and the peer copes with a lost frame (e.g. an MCU talking to its host),
//! or where the caller still has the payload to resend() it (e.g. Blocking<Mode::Chunked>).
template <size_t Addresses>
class Link<Mode::Chunked, Addresses> : public Detail::LinkState<Addresses> {
    using Received = typename Detail::LinkState<Addresses>::Received;

public:
    static constexpr Mode mode { Mode::Chunked };

    enum class Event : uint8_t {
        None, // Nothing for the caller (e.g. an invalid frame, or an ACK of nothing outstanding)
        Data, // An I-frame or UI frame with data: Frame::payload
        Duplicate, // A retransmitted I-frame that was already received: ACKed again, but no data
        Acknowledged, // The outstanding I-frame was ACKed
        Lost, // The outstanding I-frame was NACKed or timed out: it can't be retransmitted
    };

    //! @param chunk Scratch buffer frames are encoded through (e.g. 16 or 64 bytes): write() is
    //! called each time it is full. Must outlive the Link.
    explicit Link(std::span<uint8_t> chunk)
        : m_chunk(chunk)
    {
    }

    //! @brief Sends an I-frame with the next send sequence number of the address
    //! @details The frame is outstanding until receive() reports it Acknowledged or Lost, or
    //! timeout(). Sending the next I-frame before that gives up on it (it is never reported).
    //! @param write Called with each chunk: int(std::span<const uint8_t>), > 0 on success
    //! @return The encoded size, or a negative error code from <cerrno> or the result of the first
    //! failed write() (then the frame is unfinished: the receiver drops it at the next flag)
    template <typename Write>
    int send(Address address, std::span<const uint8_t> payload, Write&& write)
    {
        return this->information(address, payload, [this, &write](const Frame& frame) { return encode(frame, m_chunk, write); });
    }

    //! @brief Sends the last I-frame again with its sequence number, e.g. after it was Lost
    //! @details The Link doesn't keep the frame: pass the same payload as to send(). It is
    //! outstanding again, and a receiver that got it before takes it as a duplicate.
    //! @param write Called with each chunk: int(std::span<const uint8_t>), > 0 on success
    //! @return The encoded size, or a negative error code from <cerrno> (-EINVAL for no payload or
    //! when no I-frame was sent yet) or the result of the first failed write()
    template <typename Write>
    int resend(std::span<const uint8_t> payload, Write&& write)
    {
        return this->resendInformation(payload, [this, &write](const Frame& frame) { return encode(frame, m_chunk, write); });
    }

    //! @brief Sends a UI frame: no sequence number and never acknowledged
    //! @return The encoded size, or a negative error code from <cerrno> or write()
    template <typename Write>
    int sendUnnumbered(Address address, std::span<const uint8_t> payload, Write&& write)
    {
        if (payload.empty())
            return -EINVAL;

        return encode(this->unnumbered(address, payload), m_chunk, write);
    }

    //! @brief Handles a frame the Decoder ended: sends its ACK/NACK and tells what it was
    //! @param write Called with the ACK/NACK to send: int(std::span<const uint8_t>)
    template <typename Write>
    Event receive(DecodeResult result, const Frame& frame, Write&& write)
    {
        switch (this->receiveFrame(result, frame, write)) {
        case Received::Data:
            return Event::Data;
        case Received::Duplicate:
            return Event::Duplicate;
        case Received::Acknowledged:
            return Event::Acknowledged;
        case Received::Rejected:
            this->release();
            return Event::Lost;
        case Received::None:
            break;
        }

        return Event::None;
    }

    //! @brief Call when the outstanding I-frame wasn't ACKed in time (the Link keeps no time)
    //! @return Lost when an I-frame was outstanding (it no longer is), otherwise None
    Event timeout()
    {
        if (!this->outstanding())
            return Event::None;

        this->release();
        return Event::Lost;
    }

private:
    std::span<uint8_t> m_chunk;
};

//! @brief A link with a write buffer holding the outstanding I-frame, which it retransmits after
//! a NACK or a timeout, up to the given number of retries
template <size_t Addresses>
class Link<Mode::Buffered, Addresses> : public Detail::LinkState<Addresses> {
    using Received = typename Detail::LinkState<Addresses>::Received;

public:
    static constexpr Mode mode { Mode::Buffered };

    enum class Event : uint8_t {
        None, // Nothing for the caller (e.g. an invalid frame, or an ACK of nothing outstanding)
        Data, // An I-frame or UI frame with data: Frame::payload
        Duplicate, // A retransmitted I-frame that was already received: ACKed again, but no data
        Acknowledged, // The outstanding I-frame was ACKed
        Retransmitted, // The outstanding I-frame was NACKed or timed out, and sent again
        Failed, // The outstanding I-frame was NACKed or timed out after the retries: given up
    };

    //! @param writeBuffer Holds the encoded outstanding I-frame: encodedSizeMax() of the largest
    //! payload sent. Must outlive the Link.
    //! @param retries The retransmissions after a NACK or timeout before an I-frame is Failed
    explicit Link(std::span<uint8_t> writeBuffer, uint8_t retries = 1)
        : m_buffer(writeBuffer)
        , m_retries(retries)
    {
    }

    //! @brief Sends an I-frame with the next send sequence number of the address
    //! @details The frame is outstanding until receive() or timeout() reports it Acknowledged or
    //! Failed, or release().
    //! @param write Called with the encoded frame: int(std::span<const uint8_t>), > 0 on success
    //! @return The encoded size, or a negative error code from <cerrno> (-EBUSY while an I-frame is
    //! outstanding, -EMSGSIZE when it doesn't fit the write buffer) or the result of a failed write()
    template <typename Write>
    int send(Address address, std::span<const uint8_t> payload, Write&& write)
    {
        if (this->outstanding())
            return -EBUSY;

        const auto size { this->information(address, payload, [this, &write](const Frame& frame) { return encodeAndWrite(frame, write); }) };
        if (size > 0) {
            m_size = static_cast<size_t>(size);
            m_tries = 0;
        }
        return size;
    }

    //! @brief Sends a UI frame: no sequence number and never acknowledged
    //! @details It is encoded into the write buffer, so not while an I-frame is outstanding.
    //! @return The encoded size, or a negative error code from <cerrno> (-EBUSY while an I-frame is
    //! outstanding, -EMSGSIZE when it doesn't fit the write buffer) or the result of a failed write()
    template <typename Write>
    int sendUnnumbered(Address address, std::span<const uint8_t> payload, Write&& write)
    {
        if (payload.empty())
            return -EINVAL;
        if (this->outstanding())
            return -EBUSY;

        return encodeAndWrite(this->unnumbered(address, payload), write);
    }

    //! @brief Handles a frame the Decoder ended: sends its ACK/NACK, retransmits the outstanding
    //! I-frame when it was NACKed, and tells what it was
    //! @param write Called with the ACK/NACK or retransmission to send: int(std::span<const uint8_t>)
    template <typename Write>
    Event receive(DecodeResult result, const Frame& frame, Write&& write)
    {
        switch (this->receiveFrame(result, frame, write)) {
        case Received::Data:
            return Event::Data;
        case Received::Duplicate:
            return Event::Duplicate;
        case Received::Acknowledged:
            return Event::Acknowledged;
        case Received::Rejected:
            return retransmit(write);
        case Received::None:
            break;
        }

        return Event::None;
    }

    //! @brief Call when the outstanding I-frame wasn't ACKed in time (the Link keeps no time)
    //! @param write Called with the retransmission: int(std::span<const uint8_t>)
    //! @return Retransmitted (restart the timer) or Failed when an I-frame was outstanding,
    //! otherwise None
    template <typename Write>
    Event timeout(Write&& write)
    {
        if (!this->outstanding())
            return Event::None;

        return retransmit(write);
    }

private:
    template <typename Write>
    int encodeAndWrite(const Frame& frame, Write& write)
    {
        const auto size { encode(frame, m_buffer) };
        if (size <= 0)
            return size;

        const auto written { write(std::span<const uint8_t>(m_buffer).first(static_cast<size_t>(size))) };
        return (written <= 0) ? written : size;
    }

    template <typename Write>
    Event retransmit(Write& write)
    {
        if ((m_tries >= m_retries) || (write(std::span<const uint8_t>(m_buffer).first(m_size)) <= 0)) {
            this->release();
            return Event::Failed;
        }

        m_tries++;
        return Event::Retransmitted;
    }

    std::span<uint8_t> m_buffer;
    size_t m_size { 0 };
    uint8_t m_retries;
    uint8_t m_tries { 0 };
};

} // namespace Hdlcpp
