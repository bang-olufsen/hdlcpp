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

// libFuzzer target. The first input byte picks the scenario, the rest drives it:
//
// - Decode: arbitrary bytes into the Decoder, fed byte by byte and as spans in random pieces.
// - RoundTrip: a random frame encoded byte by byte, into a buffer and through every chunk size,
//   then decoded again.
// - Link: two Hdlcpp, one with a small chunk and one with a full-size one, talking over two lossy
//   channels. The fuzzer sends, resends, delivers, drops, corrupts and duplicates frames and fires
//   timeouts. Data must arrive intact, in order and at most once.

#include <hdlcpp/Hdlcpp.hpp>

#include <fuzzer/FuzzedDataProvider.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>

namespace {

#define FUZZ_CHECK(condition)                                                                       \
    do {                                                                                            \
        if (!(condition)) {                                                                         \
            std::fprintf(stderr, "%s:%d: FUZZ_CHECK(%s) failed\n", __FILE__, __LINE__, #condition); \
            std::abort();                                                                           \
        }                                                                                           \
    } while (false)

using Bytes = std::vector<uint8_t>;

constexpr size_t PayloadSizeMax { 64 };

enum class Scenario : uint8_t {
    Decode,
    RoundTrip,
    Link,
    Count,
};

bool sameFrame(const Hdlcpp::Frame& a, const Hdlcpp::Frame& b)
{
    return (a.address == b.address) && (a.type == b.type) && (a.sequenceNumber == b.sequenceNumber)
        && std::equal(a.payload.begin(), a.payload.end(), b.payload.begin(), b.payload.end());
}

void checkFrame(const Hdlcpp::Decoder& decoder, std::span<const uint8_t> buffer)
{
    const auto& payload { decoder.frame().payload };
    FUZZ_CHECK(payload.size() <= buffer.size());
    FUZZ_CHECK(payload.empty() || ((payload.data() >= buffer.data()) && (payload.data() + payload.size() <= buffer.data() + buffer.size())));
}

// Byte by byte and in spans must give the same results and frames
void fuzzDecode(FuzzedDataProvider& provider)
{
    std::array<uint8_t, PayloadSizeMax> byteBuffer {};
    std::array<uint8_t, PayloadSizeMax> spanBuffer {};
    const auto size { provider.ConsumeIntegralInRange<size_t>(0, PayloadSizeMax) };
    Hdlcpp::Decoder byteDecoder { std::span(byteBuffer).first(size) };
    Hdlcpp::Decoder spanDecoder { std::span(spanBuffer).first(size) };

    const auto pieceSize { provider.ConsumeIntegralInRange<size_t>(1, 32) };
    const auto data { provider.ConsumeRemainingBytes<uint8_t>() };

    std::vector<std::pair<Hdlcpp::DecodeResult, Bytes>> byteResults;
    for (const auto byte : data) {
        const auto result { byteDecoder.push(byte) };
        if (result == Hdlcpp::DecodeResult::Incomplete)
            continue;
        checkFrame(byteDecoder, std::span(byteBuffer).first(size));
        const auto& payload { byteDecoder.frame().payload };
        byteResults.emplace_back(result, Bytes(payload.begin(), payload.end()));
    }

    std::vector<std::pair<Hdlcpp::DecodeResult, Bytes>> spanResults;
    std::span<const uint8_t> rest { data };
    while (!rest.empty()) {
        auto piece { rest.first(std::min(pieceSize, rest.size())) };
        while (!piece.empty()) {
            const auto [consumed, result] { spanDecoder.push(piece) };
            FUZZ_CHECK((consumed > 0) && (consumed <= piece.size()));
            if (result != Hdlcpp::DecodeResult::Incomplete) {
                FUZZ_CHECK(piece[consumed - 1] == Hdlcpp::FlagSequence);
                checkFrame(spanDecoder, std::span(spanBuffer).first(size));
                const auto& payload { spanDecoder.frame().payload };
                spanResults.emplace_back(result, Bytes(payload.begin(), payload.end()));
            }
            piece = piece.subspan(consumed);
        }
        rest = rest.subspan(std::min(pieceSize, rest.size()));
    }

    FUZZ_CHECK(byteResults == spanResults);
}

// Every way of encoding gives the same bytes, and they decode to the frame again
void fuzzRoundTrip(FuzzedDataProvider& provider)
{
    constexpr std::array types {
        Hdlcpp::FrameType::Information,
        Hdlcpp::FrameType::ReceiveReady,
        Hdlcpp::FrameType::Reject,
        Hdlcpp::FrameType::UnnumberedInformation,
    };

    const auto address { provider.ConsumeIntegral<Hdlcpp::Address>() };
    const auto type { types[provider.ConsumeIntegralInRange<size_t>(0, types.size() - 1)] };
    const auto sequenceNumber { static_cast<uint8_t>(type == Hdlcpp::FrameType::UnnumberedInformation ? 0 : provider.ConsumeIntegralInRange<uint8_t>(0, 7)) };
    const auto payload { provider.ConsumeBytes<uint8_t>(provider.ConsumeIntegralInRange<size_t>(0, PayloadSizeMax)) };
    const Hdlcpp::Frame frame { address, type, sequenceNumber, payload };

    Bytes encoded;
    Hdlcpp::encode(frame, [&encoded](uint8_t value) { encoded.push_back(value); });
    FUZZ_CHECK(encoded.size() <= Hdlcpp::encodedSizeMax(payload.size()));
    FUZZ_CHECK(encoded.front() == Hdlcpp::FlagSequence);
    FUZZ_CHECK(encoded.back() == Hdlcpp::FlagSequence);
    FUZZ_CHECK(std::count(encoded.begin(), encoded.end(), Hdlcpp::FlagSequence) == 2);

    std::array<uint8_t, Hdlcpp::encodedSizeMax(PayloadSizeMax)> buffer {};
    FUZZ_CHECK(Hdlcpp::encode(frame, buffer) == static_cast<int>(encoded.size()));
    FUZZ_CHECK(std::equal(encoded.begin(), encoded.end(), buffer.begin()));
    if (!encoded.empty())
        FUZZ_CHECK(Hdlcpp::encode(frame, std::span(buffer).first(encoded.size() - 1)) == -EMSGSIZE);

    for (size_t chunkSize = 1; chunkSize <= encoded.size(); chunkSize++) {
        Bytes chunked;
        std::array<uint8_t, Hdlcpp::encodedSizeMax(PayloadSizeMax)> chunk {};
        const auto size { Hdlcpp::encode(frame, std::span(chunk).first(chunkSize), [&chunked, chunkSize](std::span<const uint8_t> data) {
            FUZZ_CHECK(!data.empty() && (data.size() <= chunkSize));
            chunked.insert(chunked.end(), data.begin(), data.end());
            return static_cast<int>(data.size());
        }) };
        FUZZ_CHECK(size == static_cast<int>(encoded.size()));
        FUZZ_CHECK(chunked == encoded);
    }

    std::array<uint8_t, PayloadSizeMax> decoded {};
    Hdlcpp::Decoder decoder { std::span(decoded).first(payload.size()) };
    const auto [consumed, result] { decoder.push(encoded) };
    FUZZ_CHECK(consumed == encoded.size());
    FUZZ_CHECK(result == Hdlcpp::DecodeResult::Complete);
    FUZZ_CHECK(sameFrame(decoder.frame(), frame));

    // A shorter buffer can't hold it
    if (!payload.empty()) {
        Hdlcpp::Decoder small { std::span(decoded).first(payload.size() - 1) };
        FUZZ_CHECK(small.push(encoded).result == Hdlcpp::DecodeResult::Overflow);
    }
}

// One end of the link: an Hdlcpp and what it received
struct Station {
    // Address Addresses + 1 is used too, but isn't listed
    static constexpr Hdlcpp::Address Addresses { 2 };

    explicit Station(std::span<uint8_t> linkBuffer)
        : link(readBuffer, linkBuffer)
    {
    }

    std::array<uint8_t, PayloadSizeMax> readBuffer {};
    Hdlcpp::Hdlcpp<Hdlcpp::Config { .addresses = Hdlcpp::addressRange<1, Addresses>(), .retries = 1 }> link;

    // I-frame payloads start with a counter: they must be received in order and at most once
    uint16_t nextCounter { 1 };
    uint16_t lastReceived { 0 };
    // The payload of the last I-frame, for resend()
    Bytes lastSent;
};

// A FIFO of the writes of one operation each: frames are only lost, corrupted or duplicated whole
using Channel = std::deque<Bytes>;

struct Collector {
    Bytes bytes;
    int operator()(std::span<const uint8_t> data)
    {
        bytes.insert(bytes.end(), data.begin(), data.end());
        return static_cast<int>(data.size());
    }
};

bool isFraming(uint8_t value)
{
    return (value == Hdlcpp::FlagSequence) || (value == Hdlcpp::ControlEscape);
}

void post(Channel& channel, Collector& collector)
{
    if (!collector.bytes.empty())
        channel.push_back(std::move(collector.bytes));
    collector.bytes.clear();
}

template <typename Sender>
void send(Sender& sender, Channel& channel, FuzzedDataProvider& provider)
{
    const auto address { provider.ConsumeIntegralInRange<Hdlcpp::Address>(1, Sender::Addresses + 1) };
    const auto unnumbered { provider.ConsumeBool() };
    auto payload { provider.ConsumeBytes<uint8_t>(provider.ConsumeIntegralInRange<size_t>(0, PayloadSizeMax - 2)) };
    // A UI frame starts with counter 0: it isn't ordered
    const uint16_t counter { unnumbered ? uint16_t { 0 } : sender.nextCounter };
    payload.insert(payload.begin(), { static_cast<uint8_t>(counter >> 8), static_cast<uint8_t>(counter) });

    Collector collector;
    const auto result { unnumbered ? sender.link.sendUnnumbered(address, payload, collector) : sender.link.send(address, payload, collector) };
    if (address > Sender::Addresses)
        FUZZ_CHECK((result == -EINVAL) && collector.bytes.empty());
    if ((result > 0) && !unnumbered) {
        sender.nextCounter++;
        sender.lastSent = payload;
    }
    post(channel, collector);
}

template <typename Receiver>
void deliver(Receiver& receiver, Channel& from, Channel& to, FuzzedDataProvider& provider)
{
    if (from.empty())
        return;

    auto bytes { std::move(from.front()) };
    from.pop_front();

    // Corrupt one byte at most: the FCS detects every single byte error. Flags and escapes are
    // left alone: changing the framing shifts or splits the frame, which the FCS can't always see.
    if (provider.ConsumeBool() && !bytes.empty()) {
        auto& byte { bytes[provider.ConsumeIntegralInRange<size_t>(0, bytes.size() - 1)] };
        const auto corrupted { static_cast<uint8_t>(byte ^ provider.ConsumeIntegralInRange<uint8_t>(1, 0xff)) };
        if (!isFraming(byte) && !isFraming(corrupted))
            byte = corrupted;
    }

    std::span<const uint8_t> rest { bytes };
    while (!rest.empty()) {
        Collector collector;
        const auto event { receiver.link.receive(rest, collector) };
        if (event == Hdlcpp::Event::Data) {
            const auto& frame { receiver.link.frame() };
            FUZZ_CHECK(frame.payload.size() >= 2);
            const uint16_t counter = static_cast<uint16_t>((frame.payload[0] << 8) | frame.payload[1]);
            if (frame.type == Hdlcpp::FrameType::Information) {
                FUZZ_CHECK(counter > receiver.lastReceived);
                receiver.lastReceived = counter;
            } else {
                FUZZ_CHECK(frame.type == Hdlcpp::FrameType::UnnumberedInformation);
                FUZZ_CHECK(counter == 0);
            }
        }
        post(to, collector);
    }
}

void duplicate(Channel& channel)
{
    if (!channel.empty())
        channel.insert(channel.begin() + 1, channel.front());
}

void fuzzLink(FuzzedDataProvider& provider)
{
    std::array<uint8_t, 16> chunk {};
    std::array<uint8_t, Hdlcpp::encodedSizeMax(PayloadSizeMax)> writeBuffer {};
    Station a(chunk);
    Station b(writeBuffer);
    Channel aToB;
    Channel bToA;

    while (provider.remaining_bytes() > 0) {
        switch (provider.ConsumeIntegralInRange<int>(0, 11)) {
        case 0:
            send(a, aToB, provider);
            break;
        case 1:
            send(b, bToA, provider);
            break;
        case 2:
            deliver(b, aToB, bToA, provider);
            break;
        case 3:
            deliver(a, bToA, aToB, provider);
            break;
        case 4:
            if (!aToB.empty())
                aToB.pop_front();
            break;
        case 5:
            if (!bToA.empty())
                bToA.pop_front();
            break;
        case 6:
            duplicate(provider.ConsumeBool() ? aToB : bToA);
            break;
        case 7:
            a.link.timeout();
            break;
        case 8:
            b.link.timeout();
            break;
        case 9:
            (provider.ConsumeBool() ? a.link : b.link).resetReceiver();
            break;
        case 10: {
            Collector collector;
            a.link.resend(a.lastSent, collector);
            post(aToB, collector);
            break;
        }
        case 11: {
            Collector collector;
            b.link.resend(b.lastSent, collector);
            post(bToA, collector);
            break;
        }
        }
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    FuzzedDataProvider provider(data, size);
    switch (static_cast<Scenario>(provider.ConsumeIntegralInRange<uint8_t>(0, static_cast<uint8_t>(Scenario::Count) - 1))) {
    case Scenario::Decode:
        fuzzDecode(provider);
        break;
    case Scenario::RoundTrip:
        fuzzRoundTrip(provider);
        break;
    case Scenario::Link:
        fuzzLink(provider);
        break;
    case Scenario::Count:
        break;
    }

    return 0;
}
