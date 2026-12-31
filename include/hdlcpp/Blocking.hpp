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

// Opt in: Blocking, read()/write() on top of Hdlcpp for a reader thread and writer threads.
// It needs Hdlcpp::TransportRead and TransportWrite (callables taking a span and returning an
// int), Hdlcpp::Mutex (with lock()/unlock()) and Hdlcpp::sleepMilliseconds(): the standard
// library and Zephyr versions are included, other platforms provide their own in HdlcppPlatform.hpp,
// e.g. with etl::delegate or mbed::Callback for the transport.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <utility>

#include <hdlcpp/Hdlcpp.hpp>

#if __has_include(<HdlcppPlatform.hpp>)
#include <HdlcppPlatform.hpp>
#elif defined(__ZEPHYR__)
#include <hdlcpp/platform/Zephyr.hpp>
#else
#include <hdlcpp/platform/Std.hpp>
#endif

namespace Hdlcpp {

struct ReadResponse {
    int size;
    Address address;
};

//! @brief Blocking read()/write() on top of Hdlcpp, for one reader thread and writer threads
//!
//! read() is expected to run continuously in one thread, as it receives the ACKs write() waits
//! for. One mutex guards the link and the transport writes, and is never held while waiting.
//!
//! write() returns once the I-frame is ACKed, or -ETIME when it isn't after the retries (a NACK
//! or timeout each). The caller's payload is valid until write() returns, so write() encodes it
//! again to retransmit it and no frame is kept.
//!
//! @tparam Configuration The compile-time settings, see Config
template <Config Configuration>
class Blocking {
public:
    //! @param read Reads from the transport layer (e.g. UART), may block
    //! @param write Writes to the transport layer (e.g. UART)
    //! @param readBuffer Holds the payload of a received frame: the largest payload expected
    //! @param writeBuffer The chunk frames are encoded and written through: small (e.g. 64 bytes)
    //! to save RAM, or encodedSizeMax() of the largest payload to write a frame in one call
    //! @param writeTimeout The time in milliseconds to wait for an ACK/NACK, 0 to not wait. The
    //! retransmissions after a timeout or NACK are Config::retries.
    Blocking(TransportRead read, TransportWrite write, std::span<uint8_t> readBuffer, std::span<uint8_t> writeBuffer,
        uint16_t writeTimeout = 100)
        : m_transportRead(std::move(read))
        , m_transportWrite(std::move(write))
        , m_hdlcpp(readBuffer, writeBuffer)
        , m_writeTimeout(writeTimeout)
    {
    }

    //! @brief Reads the payload of the next I-frame or UI frame, handling the ACKs/NACKs on the way
    //! @param buffer Receives the payload
    //! @return The payload size and address. 0 for a duplicate or when the transport read returned
    //! 0, otherwise a negative error code
    //! from <cerrno>: -EMSGSIZE for a payload larger than buffer or the read buffer (the frame is
    //! dropped), the transport's error, or when closed: -ENOMSG for no payload, -EIO for an
    //! invalid frame.
    ReadResponse read(std::span<uint8_t> buffer)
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

                const auto event { receive() };
                const auto& frame { m_hdlcpp.frame() };
                if (event == Event::Data) {
                    if (frame.payload.size() > buffer.size())
                        return { -EMSGSIZE, frame.address };
                    std::copy(frame.payload.begin(), frame.payload.end(), buffer.begin());
                    return { static_cast<int>(frame.payload.size()), frame.address };
                }
                if (event == Event::Duplicate)
                    return { 0, frame.address };
                if (event == Event::Invalid) {
                    result = -EIO;
                    break;
                }
                if (event == Event::Overflow)
                    return { -EMSGSIZE, frame.address };
                result = -ENOMSG; // Nothing for the caller yet (e.g. an ACK): keep decoding
            }
        } while (!m_stopped);

        return { result, m_hdlcpp.frame().address };
    }

    //! @brief Writes data in an I-frame and waits for its ACK (thread safe)
    //! @param address Address of the frame, one listed in the Config
    //! @param buffer Buffer storing the data to be sent
    //! @return The number of bytes sent if positive or an error code from <cerrno>: -ETIME when
    //! not ACKed after the retries, -EINVAL for an address that isn't listed in the Config. A
    //! success means the I-frame was ACKed, which the receiver also does for a duplicate: see the
    //! sequence numbers in Hdlcpp.
    int write(Address address, std::span<const uint8_t> buffer)
    {
        if (buffer.empty())
            return -EINVAL;

        // Stop-and-wait: one I-frame at a time, so wait for a write in another thread first
        for (;;) {
            {
                std::lock_guard lock(m_mutex);
                if (!m_writing) {
                    m_writeEvent = Event::None;
                    if (const auto size { m_hdlcpp.send(address, buffer, m_transportWrite) }; size <= 0)
                        return size;
                    if (m_writeTimeout == 0) {
                        m_hdlcpp.release();
                        return static_cast<int>(buffer.size());
                    }
                    m_writing = true;
                    break;
                }
            }
            sleepMilliseconds(1);
        }

        const auto error { waitForAcknowledge(buffer) };
        const auto result { error < 0 ? error : static_cast<int>(buffer.size()) };

        std::lock_guard lock(m_mutex);
        m_hdlcpp.release();
        m_writing = false;
        return result;
    }

    //! @brief Writes data in an unnumbered information (UI) frame (thread safe)
    //! @details The receiver doesn't acknowledge UI frames, so this returns once the frame
    //! is written to the transport. Use it on links where the transport confirms delivery.
    //! @param address Address of the frame, one listed in the Config
    //! @param buffer Buffer storing the data to be sent
    //! @return The number of bytes sent if positive or an error code from <cerrno>
    int writeUnnumbered(Address address, std::span<const uint8_t> buffer)
    {
        // No need to wait for an outstanding I-frame: the chunk is only used while the mutex is held
        std::lock_guard lock(m_mutex);
        const auto size { m_hdlcpp.sendUnnumbered(address, buffer, m_transportWrite) };
        return (size <= 0) ? size : static_cast<int>(buffer.size());
    }

    //! @brief Makes read() return once it has decoded the bytes of its current transport read
    void close()
    {
        m_stopped = true;
    }

private:
    //! @return Whether write() waits for the event of its I-frame
    static constexpr bool isWriteEvent(Event event)
    {
        return (event == Event::Acknowledged) || (event == Event::Lost);
    }

    Event receive()
    {
        std::lock_guard lock(m_mutex);
        const auto event { m_hdlcpp.receive(m_pending, m_transportWrite) };
        if (isWriteEvent(event))
            m_writeEvent = event;
        return event;
    }

    //! @param payload The payload of the outstanding I-frame, to retransmit it
    //! @return 0 once the outstanding I-frame is ACKed, -ETIME when it isn't after the retries,
    //! or the transport's error from a retransmission
    int waitForAcknowledge(std::span<const uint8_t> payload)
    {
        for (;;) {
            const auto event { waitForWriteEvent() };
            if (event == Event::Acknowledged)
                return 0;

            std::lock_guard lock(m_mutex);
            if (event == Event::None) {
                // Answered meanwhile: the next wait returns it
                if (!m_hdlcpp.outstanding())
                    continue;
                m_hdlcpp.timeout();
            }

            // NACKed or timed out: send it again, until the link's retries are used
            if (const auto result { m_hdlcpp.resend(payload, m_transportWrite) }; result <= 0)
                return result < 0 ? result : -EIO;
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
    Hdlcpp<Configuration> m_hdlcpp;
    std::array<uint8_t, ReadChunkSize> m_readChunk {};
    std::span<const uint8_t> m_pending {};
    uint16_t m_writeTimeout;
    bool m_writing { false }; // A write() owns the outstanding I-frame, guarded by m_mutex
    std::atomic<Event> m_writeEvent { Event::None };
    std::atomic<bool> m_stopped { false };
};

} // namespace Hdlcpp
