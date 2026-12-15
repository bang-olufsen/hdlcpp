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

#include <cstddef>
#include <cstdint>
#include <span>

#include <hdlcpp/core/Frame.hpp>

namespace Hdlcpp {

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

} // namespace Hdlcpp
