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

// Checks hdlcpp builds and runs as a Zephyr module: the full test suite is in test/ (x86)

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <hdlcpp/Blocking.hpp>

#include <array>

namespace {

constexpr uint8_t s_payload[] { 0x55, Hdlcpp::FlagSequence, Hdlcpp::ControlEscape };
constexpr Hdlcpp::Config s_config { .addresses = Hdlcpp::addresses(0x01, 0x02), .retries = 1 };

struct Writes {
    std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> frame {};
    size_t size { 0 };
    size_t count { 0 };

    int operator()(std::span<const uint8_t> data)
    {
        std::copy(data.begin(), data.end(), frame.begin());
        size = data.size();
        count++;
        return static_cast<int>(data.size());
    }
};

} // namespace

ZTEST_SUITE(hdlcpp, nullptr, nullptr, nullptr, nullptr, nullptr);

ZTEST(hdlcpp, test_config)
{
    zassert_true(Hdlcpp::Hdlcpp<s_config>::isListed(0x02));
    zassert_false(Hdlcpp::Hdlcpp<s_config>::isListed(0x03));
}

ZTEST(hdlcpp, test_round_trip_every_address)
{
    std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> encoded {};
    std::array<uint8_t, sizeof(s_payload)> decoded {};
    Hdlcpp::Decoder decoder { decoded };

    for (int address = 0; address <= 0xff; address++) {
        const Hdlcpp::Frame frame { static_cast<Hdlcpp::Address>(address), Hdlcpp::FrameType::Information, 5, s_payload };
        const auto size { Hdlcpp::encode(frame, encoded) };
        zassert_true(size > 0);

        const auto [consumed, result] { decoder.push(std::span<const uint8_t>(encoded).first(static_cast<size_t>(size))) };
        zassert_equal(consumed, static_cast<size_t>(size));
        zassert_equal(result, Hdlcpp::DecodeResult::Complete);
        zassert_equal(decoder.frame().address, address);
        zassert_equal(decoder.frame().sequenceNumber, 5);
        zassert_true(std::ranges::equal(decoder.frame().payload, s_payload));
    }
}

ZTEST(hdlcpp, test_send_and_receive)
{
    // A sender with a small chunk and a receiver with a full-size one: delivered once, ACKed twice
    using Event = Hdlcpp::Event;
    std::array<uint8_t, sizeof(s_payload)> senderRead {};
    std::array<uint8_t, sizeof(s_payload)> receiverRead {};
    std::array<uint8_t, 4> chunk {};
    std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> fullChunk {};
    Hdlcpp::Hdlcpp<s_config> sender { senderRead, chunk };
    Hdlcpp::Hdlcpp<s_config> receiver { receiverRead, fullChunk };

    std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> encoded {};
    size_t encodedSize { 0 };
    const auto collect = [&](std::span<const uint8_t> data) {
        std::copy(data.begin(), data.end(), encoded.begin() + encodedSize);
        encodedSize += data.size();
        return static_cast<int>(data.size());
    };
    zassert_true(sender.send(0x01, s_payload, collect) > 0);
    zassert_true(sender.outstanding());

    Writes acks;
    for (const auto expected : { Event::Data, Event::Duplicate }) {
        std::span<const uint8_t> bytes { std::span<const uint8_t>(encoded).first(encodedSize) };
        zassert_equal(receiver.receive(bytes, acks), expected);
        zassert_true(bytes.empty());
        zassert_true(std::ranges::equal(receiver.frame().payload, s_payload));
    }
    zassert_equal(acks.count, 2);

    std::span<const uint8_t> ack { std::span<const uint8_t>(acks.frame).first(acks.size) };
    Writes none;
    zassert_equal(sender.receive(ack, none), Event::Acknowledged);
    zassert_false(sender.outstanding());
    zassert_equal(none.count, 0);
}

ZTEST(hdlcpp, test_resend)
{
    std::array<uint8_t, sizeof(s_payload)> readBuffer {};
    std::array<uint8_t, 16> chunk {};
    Hdlcpp::Hdlcpp<s_config> link { readBuffer, chunk };
    using Event = Hdlcpp::Event;
    Writes writes;

    zassert_true(link.send(0x01, s_payload, writes) > 0);
    zassert_equal(link.timeout(), Event::Lost);
    zassert_true(link.resend(s_payload, writes) > 0);
    zassert_equal(link.timeout(), Event::Lost);
    zassert_equal(link.resend(s_payload, writes), -ETIME);
    zassert_false(link.outstanding());
}

ZTEST(hdlcpp, test_blocking_unnumbered)
{
    // A loopback transport: what is written is read back
    static std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> loopback {};
    static size_t loopbackSize { 0 };
    static std::array<uint8_t, sizeof(s_payload)> readBuffer {};
    static std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> writeBuffer {};

    Hdlcpp::Blocking<s_config> hdlcpp {
        [](std::span<uint8_t> buffer) {
            const auto size { std::min(buffer.size(), loopbackSize) };
            std::copy_n(loopback.begin(), size, buffer.begin());
            std::copy(loopback.begin() + size, loopback.begin() + loopbackSize, loopback.begin());
            loopbackSize -= size;
            return static_cast<int>(size);
        },
        [](std::span<const uint8_t> buffer) {
            std::copy(buffer.begin(), buffer.end(), loopback.begin());
            loopbackSize = buffer.size();
            return static_cast<int>(buffer.size());
        },
        readBuffer,
        writeBuffer,
    };
    hdlcpp.close();

    zassert_equal(hdlcpp.writeUnnumbered(0x02, s_payload), static_cast<int>(sizeof(s_payload)));

    std::array<uint8_t, sizeof(s_payload)> data {};
    const auto response { hdlcpp.read(data) };
    zassert_equal(response.size, static_cast<int>(sizeof(s_payload)));
    zassert_equal(response.address, 0x02);
    zassert_true(std::ranges::equal(data, s_payload));
}
