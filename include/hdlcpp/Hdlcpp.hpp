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
// - The core (encode(), Decoder, Link) does no I/O, takes no locks, doesn't allocate and
//   doesn't block. It runs in one context (e.g. a work queue) and the caller owns all buffers.
// - Hdlcpp is a blocking read()/write() wrapper on top of the core, for a reader thread plus
//   writer threads (e.g. on Linux).
//
// Include this header only: it includes the parts the configuration needs (platform/Platform.hpp).

#include <hdlcpp/platform/Platform.hpp>

#include <hdlcpp/core/Decoder.hpp>
#include <hdlcpp/core/Encode.hpp>
#include <hdlcpp/core/Frame.hpp>
#include <hdlcpp/core/Link.hpp>

#if HDLCPP_BLOCKING
#include <hdlcpp/blocking/Blocking.hpp>
#endif
