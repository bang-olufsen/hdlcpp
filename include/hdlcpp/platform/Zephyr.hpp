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

// Platform hooks of the blocking wrapper on Zephyr: function pointers for the transport, a
// k_mutex and k_msleep(). Provide HdlcppPlatform.hpp for a transport with state, e.g. an
// etl::delegate.

#include <zephyr/kernel.h>

#include <cstdint>
#include <span>

namespace Hdlcpp {

using TransportRead = int (*)(std::span<uint8_t> buffer);
using TransportWrite = int (*)(std::span<const uint8_t> buffer);

class Mutex {
public:
    Mutex()
    {
        k_mutex_init(&m_mutex);
    }

    void lock()
    {
        k_mutex_lock(&m_mutex, K_FOREVER);
    }

    void unlock()
    {
        k_mutex_unlock(&m_mutex);
    }

private:
    k_mutex m_mutex;
};

inline void sleepMilliseconds(uint16_t milliseconds)
{
    k_msleep(milliseconds);
}

} // namespace Hdlcpp
