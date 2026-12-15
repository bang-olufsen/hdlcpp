#include <catch.hpp>

#include <hdlcpp/Hdlcpp.hpp>

#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

const uint8_t frameAck_seq2[6] = { 0x7e, 0xff, 0x41, 0x0a, 0xa3, 0x7e };
const uint8_t frameAck_seq3[6] = { 0x7e, 0xff, 0x61, 0x08, 0x82, 0x7e };
const uint8_t frameNack_seq1[6] = { 0x7e, 0xff, 0x29, 0x44, 0x4c, 0x7e };
const uint8_t frameData_seq1[7] = { 0x7e, 0xff, 0x12, 0x55, 0x36, 0xa3, 0x7e };
const uint8_t frameData_seq2[7] = { 0x7e, 0xff, 0x14, 0x55, 0xE6, 0xF7, 0x7e };
const uint8_t frameUnnumbered[7] = { 0x7e, 0xff, 0x03, 0x55, 0x7f, 0x2f, 0x7e };
const uint8_t frameDataInvalid[7] = { 0x7e, 0xff, 0x12, 0x33, 0x67, 0xf8, 0x7e };
const uint8_t frameDataDoubleFlagSequence[9] = { 0x7e, 0x7e, 0xff, 0x12, 0x55, 0x36, 0xa3, 0x7e, 0x7e };

template <size_t Size>
std::vector<uint8_t> bytes(const uint8_t (&data)[Size])
{
    return { data, data + Size };
}

std::vector<uint8_t> encoded(const Hdlcpp::Frame& frame)
{
    std::vector<uint8_t> result;
    Hdlcpp::encode(frame, [&result](uint8_t value) { result.push_back(value); });
    return result;
}

struct DecodeAll {
    std::array<uint8_t, 64> buffer {};
    Hdlcpp::Decoder decoder { buffer };
    std::vector<Hdlcpp::DecodeResult> results;
    std::vector<std::vector<uint8_t>> payloads;
    std::vector<Hdlcpp::Frame> frames;

    void push(const std::vector<uint8_t>& data)
    {
        for (const auto byte : data) {
            const auto result { decoder.push(byte) };
            if (result == Hdlcpp::DecodeResult::Incomplete)
                continue;
            results.push_back(result);
            frames.push_back(decoder.frame());
            payloads.emplace_back(decoder.frame().payload.begin(), decoder.frame().payload.end());
        }
    }
};

struct Writes {
    std::vector<std::vector<uint8_t>> frames;

    int operator()(std::span<const uint8_t> data)
    {
        frames.emplace_back(data.begin(), data.end());
        return static_cast<int>(data.size());
    }
};

} // namespace

TEST_CASE("encode", "[core]")
{
    SECTION("I-frame, ACK, NACK and UI frames match the wire format")
    {
        const uint8_t data { 0x55 };
        CHECK(encoded({ Hdlcpp::AddressBroadcast, Hdlcpp::FrameType::Information, 1, { &data, 1 } }) == bytes(frameData_seq1));
        CHECK(encoded({ Hdlcpp::AddressBroadcast, Hdlcpp::FrameType::ReceiveReady, 2, {} }) == bytes(frameAck_seq2));
        CHECK(encoded({ Hdlcpp::AddressBroadcast, Hdlcpp::FrameType::Reject, 1, {} }) == bytes(frameNack_seq1));
        CHECK(encoded({ Hdlcpp::AddressBroadcast, Hdlcpp::FrameType::UnnumberedInformation, 0, { &data, 1 } }) == bytes(frameUnnumbered));
    }

    SECTION("Escaped bytes")
    {
        const uint8_t data[] { Hdlcpp::FlagSequence, Hdlcpp::ControlEscape };
        const auto frame { encoded({ 0x01, Hdlcpp::FrameType::UnnumberedInformation, 0, data }) };
        CHECK(frame.size() == sizeof(frameUnnumbered) + 1 + 2);
        CHECK(std::count(frame.begin(), frame.end(), Hdlcpp::FlagSequence) == 2);
    }

    SECTION("encodedSizeMax holds a frame with every byte escaped")
    {
        // FCS 0x7e7e is not reachable by construction, so check the bound by brute force
        std::array<uint8_t, 4> data {};
        data.fill(Hdlcpp::FlagSequence);
        size_t largest { 0 };
        for (int address = 0; address <= 0xff; address++) {
            data[3] = static_cast<uint8_t>(address);
            largest = std::max(largest, encoded({ Hdlcpp::FlagSequence, Hdlcpp::FrameType::UnnumberedInformation, 0, data }).size());
        }
        CHECK(largest <= Hdlcpp::encodedSizeMax(data.size()));
        CHECK(Hdlcpp::SupervisoryFrameSizeMax == 10);
    }

    SECTION("Buffer too small")
    {
        const uint8_t data { 0x55 };
        const Hdlcpp::Frame frame { Hdlcpp::AddressBroadcast, Hdlcpp::FrameType::Information, 1, { &data, 1 } };
        std::array<uint8_t, sizeof(frameData_seq1)> buffer {};
        CHECK(Hdlcpp::encode(frame, std::span(buffer).first(sizeof(frameData_seq1) - 1)) == -EMSGSIZE);
        CHECK(Hdlcpp::encode(frame, std::span<uint8_t> {}) == -EMSGSIZE);
        CHECK(Hdlcpp::encode(frame, buffer) == static_cast<int>(sizeof(frameData_seq1)));
    }
}

TEST_CASE("encode through a chunk", "[core]")
{
    const uint8_t data[] { 0x55, Hdlcpp::FlagSequence, 0x01, Hdlcpp::ControlEscape, 0x02 };
    const Hdlcpp::Frame frame { 0x7e, Hdlcpp::FrameType::Information, 3, data };
    const auto expected { encoded(frame) };

    SECTION("Every chunk size gives the same bytes")
    {
        for (size_t chunkSize = 1; chunkSize <= expected.size() + 2; chunkSize++) {
            std::vector<uint8_t> chunk(chunkSize);
            std::vector<uint8_t> written;
            size_t writes { 0 };
            const auto size { Hdlcpp::encode(frame, chunk, [&](std::span<const uint8_t> part) {
                CHECK(part.size() <= chunkSize);
                written.insert(written.end(), part.begin(), part.end());
                writes++;
                return static_cast<int>(part.size());
            }) };
            CHECK(size == static_cast<int>(expected.size()));
            CHECK(written == expected);
            CHECK(writes == (expected.size() + chunkSize - 1) / chunkSize);
        }
    }

    SECTION("A failed write stops the frame")
    {
        std::array<uint8_t, 4> chunk {};
        for (const int error : { -EIO, 0 }) {
            size_t writes { 0 };
            CHECK(Hdlcpp::encode(frame, chunk, [&](std::span<const uint8_t> part) { return ++writes == 2 ? error : static_cast<int>(part.size()); }) == error);
            CHECK(writes == 2);
        }
    }

    SECTION("An empty chunk is refused")
    {
        size_t writes { 0 };
        CHECK(Hdlcpp::encode(frame, std::span<uint8_t> {}, [&](std::span<const uint8_t>) { return static_cast<int>(++writes); }) == -EINVAL);
        CHECK(writes == 0);
    }
}

TEST_CASE("decode", "[core]")
{
    DecodeAll decode;

    SECTION("Every address, frame type and sequence number")
    {
        const uint8_t data[] { 0x55, Hdlcpp::FlagSequence, Hdlcpp::ControlEscape, 0x20 };
        for (int address = 0; address <= 0xff; address++) {
            for (uint8_t sequenceNumber = 0; sequenceNumber < 8; sequenceNumber++) {
                const Hdlcpp::Frame frame { static_cast<Hdlcpp::Address>(address), Hdlcpp::FrameType::Information, sequenceNumber, data };
                decode.push(encoded(frame));
                REQUIRE(decode.results.back() == Hdlcpp::DecodeResult::Complete);
                CHECK(decode.frames.back().address == address);
                CHECK(decode.frames.back().type == Hdlcpp::FrameType::Information);
                CHECK(decode.frames.back().sequenceNumber == sequenceNumber);
                CHECK(decode.payloads.back() == std::vector<uint8_t>(std::begin(data), std::end(data)));

                decode.push(encoded({ static_cast<Hdlcpp::Address>(address), Hdlcpp::FrameType::ReceiveReady, sequenceNumber, {} }));
                REQUIRE(decode.results.back() == Hdlcpp::DecodeResult::Complete);
                CHECK(decode.frames.back().address == address);
                CHECK(decode.frames.back().type == Hdlcpp::FrameType::ReceiveReady);
                CHECK(decode.frames.back().sequenceNumber == sequenceNumber);
                CHECK(decode.payloads.back().empty());
            }
        }
    }

    SECTION("Byte by byte and back-to-back frames sharing a flag")
    {
        auto data { bytes(frameData_seq1) };
        data.insert(data.end(), frameData_seq2 + 1, frameData_seq2 + sizeof(frameData_seq2));
        decode.push(data);
        CHECK(decode.results == std::vector { Hdlcpp::DecodeResult::Complete, Hdlcpp::DecodeResult::Complete });
        CHECK(decode.frames[1].sequenceNumber == 2);
    }

    SECTION("Leading garbage and double flags are skipped")
    {
        decode.push({ 0x12, 0x34, Hdlcpp::ControlEscape });
        decode.push(bytes(frameDataDoubleFlagSequence));
        CHECK(decode.results == std::vector { Hdlcpp::DecodeResult::Complete });
        CHECK(decode.payloads[0] == std::vector<uint8_t> { 0x55 });
    }

    SECTION("Invalid FCS keeps the decoded control for a NACK")
    {
        decode.push(bytes(frameDataInvalid));
        CHECK(decode.results == std::vector { Hdlcpp::DecodeResult::Invalid });
        CHECK(decode.frames[0].type == Hdlcpp::FrameType::Information);
        CHECK(decode.frames[0].sequenceNumber == 1);
        CHECK(decode.frames[0].payload.empty());
    }

    SECTION("Too short frames are invalid")
    {
        decode.push({ 0x7e, 0xff, 0x7e });
        decode.push({ 0xff, 0x12, 0x7e });
        decode.push({ 0xff, 0x12, 0x36, 0x7e });
        CHECK(decode.results == std::vector(3, Hdlcpp::DecodeResult::Invalid));
    }

    SECTION("Abort sequence drops the frame")
    {
        auto data { bytes(frameData_seq1) };
        data.insert(data.end() - 1, Hdlcpp::ControlEscape);
        decode.push(data);
        CHECK(decode.results == std::vector { Hdlcpp::DecodeResult::Invalid });

        decode.push(bytes(frameData_seq1));
        CHECK(decode.results.back() == Hdlcpp::DecodeResult::Complete);
    }

    SECTION("Payload larger than the buffer")
    {
        std::array<uint8_t, 2> small {};
        Hdlcpp::Decoder decoder { small };
        const uint8_t data[] { 1, 2, 3 };
        Hdlcpp::DecodeResult result { Hdlcpp::DecodeResult::Incomplete };
        for (const auto byte : encoded({ 0x01, Hdlcpp::FrameType::UnnumberedInformation, 0, data }))
            if (const auto r { decoder.push(byte) }; r != Hdlcpp::DecodeResult::Incomplete)
                result = r;
        CHECK(result == Hdlcpp::DecodeResult::Overflow);

        // The FCS is held back, so a buffer of exactly the payload size is enough
        for (const auto byte : encoded({ 0x01, Hdlcpp::FrameType::UnnumberedInformation, 0, { data, 2 } }))
            if (const auto r { decoder.push(byte) }; r != Hdlcpp::DecodeResult::Incomplete)
                result = r;
        CHECK(result == Hdlcpp::DecodeResult::Complete);
        CHECK(decoder.frame().payload.size() == 2);
    }

    SECTION("Push a span stops after each frame")
    {
        auto data { bytes(frameData_seq1) };
        data.insert(data.end(), frameData_seq2, frameData_seq2 + sizeof(frameData_seq2));
        std::span<const uint8_t> pending { data };

        auto [consumed, result] { decode.decoder.push(pending) };
        CHECK(result == Hdlcpp::DecodeResult::Complete);
        CHECK(consumed == sizeof(frameData_seq1));
        CHECK(decode.decoder.frame().sequenceNumber == 1);

        pending = pending.subspan(consumed);
        CHECK(decode.decoder.push(pending).result == Hdlcpp::DecodeResult::Complete);
        CHECK(decode.decoder.frame().sequenceNumber == 2);
    }

    SECTION("UI frame with the Poll bit set")
    {
        Hdlcpp::Frame frame {};
        Hdlcpp::Detail::decodeControl(0x13, frame);
        CHECK(frame.type == Hdlcpp::FrameType::UnnumberedInformation);
    }
}

