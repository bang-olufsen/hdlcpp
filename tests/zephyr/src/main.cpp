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
    std::array<uint8_t, Hdlcpp::SupervisoryFrameSizeMax> frame {};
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
    zassert_equal(Hdlcpp::Link::MaxAddresses, CONFIG_HDLCPP_MAX_ADDRESSES);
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

ZTEST(hdlcpp, test_link_ack_and_duplicates)
{
    Hdlcpp::Link sender;
    Hdlcpp::Link receiver;
    Writes acks;
    std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> encoded {};
    std::array<uint8_t, sizeof(s_payload)> decoded {};
    Hdlcpp::Decoder decoder { decoded };

    const auto size { sender.encodeInformation(0x01, s_payload, encoded) };
    zassert_true(size > 0);
    zassert_true(sender.outstanding());

    // Received twice, e.g. after a lost ACK: delivered once, ACKed twice
    for (const auto expected : { Hdlcpp::Link::Event::Data, Hdlcpp::Link::Event::Duplicate }) {
        const auto [consumed, result] { decoder.push(std::span<const uint8_t>(encoded).first(static_cast<size_t>(size))) };
        zassert_equal(receiver.receive(result, decoder.frame(), acks), expected);
    }
    zassert_equal(acks.count, 2);

    Hdlcpp::Decoder ackDecoder { decoded };
    const auto [consumed, result] { ackDecoder.push(std::span<const uint8_t>(acks.frame).first(acks.size)) };
    Writes none;
    zassert_equal(sender.receive(result, ackDecoder.frame(), none), Hdlcpp::Link::Event::Acknowledged);
    zassert_false(sender.outstanding());
    zassert_equal(none.count, 0);
}

#if HDLCPP_BLOCKING
ZTEST(hdlcpp, test_blocking_unnumbered)
{
    // A loopback transport: what is written is read back
    static std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> loopback {};
    static size_t loopbackSize { 0 };
    static std::array<uint8_t, sizeof(s_payload)> readBuffer {};
    static std::array<uint8_t, Hdlcpp::encodedSizeMax(sizeof(s_payload))> writeBuffer {};

    Hdlcpp::Hdlcpp hdlcpp {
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
