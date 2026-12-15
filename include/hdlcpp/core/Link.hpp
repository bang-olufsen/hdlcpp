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

} // namespace Hdlcpp
