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

// Settings and platform hooks of hdlcpp, included by Hdlcpp.hpp. Settings are compile
// definitions; the Zephyr module sets them from Kconfig (CONFIG_HDLCPP_*).

// The default number of addresses a Link (and Blocking) keeps sequence numbers for: the
// MaxAddresses template argument overrides it per instance
#ifndef HDLCPP_MAX_ADDRESSES
#define HDLCPP_MAX_ADDRESSES 8
#endif

// Set to 0 to leave out the Blocking wrapper, and with it std::function and the platform
// hooks (the Zephyr module does so unless CONFIG_HDLCPP_BLOCKING)
#ifndef HDLCPP_BLOCKING
#define HDLCPP_BLOCKING 1
#endif

// The blocking wrapper needs Hdlcpp::Mutex (with lock()/unlock()) and Hdlcpp::sleepMilliseconds().
// A platform without std::mutex or std::this_thread can provide its own in HdlcppConfig.hpp.
#if HDLCPP_BLOCKING
#if __has_include(<HdlcppConfig.hpp>)
#include <HdlcppConfig.hpp>
#elif defined(__ZEPHYR__)
#include <hdlcpp/platform/Zephyr.hpp>
#else
#include <hdlcpp/platform/Std.hpp>
#endif
#endif
