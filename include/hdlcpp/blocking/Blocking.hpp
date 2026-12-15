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

// Included by Hdlcpp.hpp when HDLCPP_BLOCKING is set.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>

#include <hdlcpp/core/Decoder.hpp>
#include <hdlcpp/core/Link.hpp>
#include <hdlcpp/platform/Platform.hpp>

#if !HDLCPP_BLOCKING
#error "Include hdlcpp/Hdlcpp.hpp: the blocking wrapper needs HDLCPP_BLOCKING"
#endif

namespace Hdlcpp {

using TransportRead = std::function<int(std::span<uint8_t> buffer)>;
using TransportWrite = std::function<int(std::span<const uint8_t> buffer)>;

struct ReadResponse {
    int size;
    Address address;
};

//! @brief Blocking read()/write() on top of Link<Mode::Buffered>, for one reader thread and
//! writer threads
//!
//! read() is expected to run continuously in one thread, as it receives the ACKs write() waits
//! for (and retransmits NACKed frames). One mutex guards the link and the transport writes, and is
//! never held while waiting.
//!
//! @tparam MaxAddresses The addresses sequence numbers are kept for, see Link
template <size_t MaxAddresses = HDLCPP_MAX_ADDRESSES>
class Blocking {
public:
    using Link = ::Hdlcpp::Link<Mode::Buffered, MaxAddresses>;

    //! @param read Reads from the transport layer (e.g. UART), may block
    //! @param write Writes to the transport layer (e.g. UART)
    //! @param readBuffer Holds the payload of a received frame: the largest payload expected
    //! @param writeBuffer Holds an encoded frame: encodedSizeMax() of the largest payload sent
    //! @param writeTimeout The time in milliseconds to wait for an ACK/NACK, 0 to not wait
    //! @param writeRetries The number of retransmissions after a timeout or NACK
    Blocking(TransportRead read, TransportWrite write, std::span<uint8_t> readBuffer, std::span<uint8_t> writeBuffer,
        uint16_t writeTimeout = 100, uint8_t writeRetries = 1)
        : m_transportRead(std::move(read))
        , m_transportWrite(std::move(write))
        , m_decoder(readBuffer)
        , m_link(writeBuffer, writeRetries)
        , m_writeTimeout(writeTimeout)
    {
    }

    virtual ~Blocking() = default;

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

                switch (receive(decodeResult, frame)) {
                case Event::Data:
                    if (frame.payload.size() > buffer.size()) {
                        result = -EMSGSIZE;
                        break;
                    }
                    std::copy(frame.payload.begin(), frame.payload.end(), buffer.begin());
                    return { static_cast<int>(frame.payload.size()), frame.address };
                case Event::Duplicate:
                    return { 0, frame.address };
                case Event::None:
                case Event::Acknowledged:
                case Event::Retransmitted:
                case Event::Failed:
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
    //! @return The number of bytes sent if positive or an error code from <cerrno>: -ETIME when
    //! not ACKed after the retries
    virtual int write(Address address, std::span<const uint8_t> buffer)
    {
        if (buffer.empty())
            return -EINVAL;

        // Stop-and-wait: one I-frame at a time, so wait for a write in another thread first
        for (;;) {
            {
                std::lock_guard lock(m_mutex);
                if (!m_writing) {
                    m_writeEvent = Event::None;
                    if (const auto size { m_link.send(address, buffer, m_transportWrite) }; size <= 0)
                        return size;
                    if (m_writeTimeout == 0) {
                        m_link.release();
                        return static_cast<int>(buffer.size());
                    }
                    m_writing = true;
                    break;
                }
            }
            sleepMilliseconds(1);
        }

        const auto result { waitForAcknowledge() ? static_cast<int>(buffer.size()) : -ETIME };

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
        // The frame is encoded into the write buffer, so wait for an outstanding I-frame
        for (;;) {
            {
                std::lock_guard lock(m_mutex);
                if (!m_writing) {
                    const auto size { m_link.sendUnnumbered(address, buffer, m_transportWrite) };
                    return (size <= 0) ? size : static_cast<int>(buffer.size());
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
    using Event = typename Link::Event;

    Event receive(DecodeResult result, const Frame& frame)
    {
        std::lock_guard lock(m_mutex);
        const auto event { m_link.receive(result, frame, m_transportWrite) };
        if ((event == Event::Acknowledged) || (event == Event::Retransmitted) || (event == Event::Failed))
            m_writeEvent = event;
        return event;
    }

    //! @return Whether the outstanding I-frame was ACKed. The reader retransmits it after a NACK,
    //! this thread after a timeout.
    bool waitForAcknowledge()
    {
        for (;;) {
            switch (waitForWriteEvent()) {
            case Event::Acknowledged:
                return true;
            case Event::Failed:
                return false;
            case Event::None: {
                // None when the ACK came meanwhile: the next wait returns it
                std::lock_guard lock(m_mutex);
                if (m_link.timeout(m_transportWrite) == Event::Failed)
                    return false;
                break;
            }
            case Event::Retransmitted:
            case Event::Data:
            case Event::Duplicate:
                break;
            }
        }
    }

    //! @return The first event of the outstanding I-frame, or None after the write timeout
    Event waitForWriteEvent()
    {
        for (uint16_t i = 0; i < m_writeTimeout; i++) {
            if (const auto event { m_writeEvent.exchange(Event::None) }; event != Event::None)
                return event;
            sleepMilliseconds(1);
        }

        return m_writeEvent.exchange(Event::None);
    }

    // Read buffer of the transport: the decoder needs no more, it keeps its state between reads
    static constexpr size_t ReadChunkSize { 32 };

    Mutex m_mutex;
    TransportRead m_transportRead;
    TransportWrite m_transportWrite;
    Decoder m_decoder;
    Link m_link;
    std::array<uint8_t, ReadChunkSize> m_readChunk {};
    std::span<const uint8_t> m_pending {};
    uint16_t m_writeTimeout;
    bool m_writing { false }; // A write() owns the link's write buffer, guarded by m_mutex
    std::atomic<Event> m_writeEvent { Event::None };
    std::atomic<bool> m_stopped { false };
};

} // namespace Hdlcpp
