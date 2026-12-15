// Copyright (c) 2020 Bang & Olufsen a/s
// SPDX-License-Identifier: MIT

// Checks hdlcpp builds and runs as a Zephyr module: the full test suite is in test/ (x86)

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <hdlcpp/Hdlcpp.hpp>

#include <array>

namespace {

constexpr uint8_t s_payload[] { 0x55, Hdlcpp::FlagSequence, Hdlcpp::ControlEscape };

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
    zassert_equal(Hdlcpp::Link<Hdlcpp::Mode::Chunked>::MaxAddresses, CONFIG_HDLCPP_MAX_ADDRESSES);
    zassert_equal((Hdlcpp::Link<Hdlcpp::Mode::Buffered, 1>::MaxAddresses), 1);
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

ZTEST(hdlcpp, test_chunked_to_buffered)
{
    // A chunked sender (e.g. an MCU) and a buffered receiver: delivered once, ACKed twice
    std::array<uint8_t, 4> chunk {};
    std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> writeBuffer {};
    Hdlcpp::Link<Hdlcpp::Mode::Chunked> sender { chunk };
    Hdlcpp::Link<Hdlcpp::Mode::Buffered> receiver { writeBuffer };
    using SenderEvent = decltype(sender)::Event;
    using ReceiverEvent = decltype(receiver)::Event;

    std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> encoded {};
    size_t encodedSize { 0 };
    const auto collect = [&](std::span<const uint8_t> data) {
        std::copy(data.begin(), data.end(), encoded.begin() + encodedSize);
        encodedSize += data.size();
        return static_cast<int>(data.size());
    };
    zassert_true(sender.send(0x01, s_payload, collect) > 0);
    zassert_true(sender.outstanding());

    std::array<uint8_t, sizeof(s_payload)> decoded {};
    Hdlcpp::Decoder decoder { decoded };
    Writes acks;
    for (const auto expected : { ReceiverEvent::Data, ReceiverEvent::Duplicate }) {
        const auto [consumed, result] { decoder.push(std::span<const uint8_t>(encoded).first(encodedSize)) };
        zassert_equal(receiver.receive(result, decoder.frame(), acks), expected);
    }
    zassert_equal(acks.count, 2);

    Hdlcpp::Decoder ackDecoder { decoded };
    const auto [consumed, result] { ackDecoder.push(std::span<const uint8_t>(acks.frame).first(acks.size)) };
    Writes none;
    zassert_equal(sender.receive(result, ackDecoder.frame(), none), SenderEvent::Acknowledged);
    zassert_false(sender.outstanding());
    zassert_equal(none.count, 0);
}

ZTEST(hdlcpp, test_buffered_retransmits)
{
    std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> writeBuffer {};
    Hdlcpp::Link<Hdlcpp::Mode::Buffered> link { writeBuffer, 1 };
    using Event = decltype(link)::Event;
    Writes writes;

    zassert_true(link.send(0x01, s_payload, writes) > 0);
    zassert_equal(link.timeout(writes), Event::Retransmitted);
    zassert_equal(link.timeout(writes), Event::Failed);
    zassert_equal(writes.count, 2);
    zassert_false(link.outstanding());
}

#if HDLCPP_BLOCKING
ZTEST(hdlcpp, test_blocking_unnumbered)
{
    // A loopback transport: what is written is read back
    static std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> loopback {};
    static size_t loopbackSize { 0 };
    static std::array<uint8_t, sizeof(s_payload)> readBuffer {};
    static std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> writeBuffer {};

    Hdlcpp::Blocking<> hdlcpp {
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
#endif
