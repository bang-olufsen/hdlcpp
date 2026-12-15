#include <catch.hpp>

#include <hdlcpp/Blocking.hpp>

#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

// Most tests use every address
constexpr Hdlcpp::Config s_config { .addresses = Hdlcpp::addressRange<0x00, 0xff>(), .retries = 1 };
constexpr Hdlcpp::Config s_pair { .addresses = Hdlcpp::addresses(0x01, 0x02), .retries = 1 };
constexpr Hdlcpp::Config s_twoRetries { .addresses = Hdlcpp::addressRange<0x00, 0xff>(), .retries = 2 };
constexpr Hdlcpp::Config s_threeRetries { .addresses = Hdlcpp::addressRange<0x00, 0xff>(), .retries = 3 };
constexpr Hdlcpp::Config s_manyRetries { .addresses = Hdlcpp::addressRange<0x00, 0xff>(), .retries = 50 };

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

namespace {

// An Hdlcpp with its own read buffer, which also takes whole encoded frames
template <Hdlcpp::Config Configuration>
class TestLink : private std::array<uint8_t, 16>, public Hdlcpp::Hdlcpp<Configuration> {
public:
    explicit TestLink(std::span<uint8_t> chunk)
        : Hdlcpp::Hdlcpp<Configuration>(*this, chunk)
    {
    }

    // The last event that wasn't None
    template <typename Write>
    Hdlcpp::Event receiveBytes(const std::vector<uint8_t>& bytes, Write&& write)
    {
        std::span<const uint8_t> rest { bytes };
        auto event { Hdlcpp::Event::None };
        while (!rest.empty()) {
            if (const auto received { this->receive(rest, write) }; received != Hdlcpp::Event::None)
                event = received;
        }
        return event;
    }

    template <typename Write>
    Hdlcpp::Event receiveFrame(const Hdlcpp::Frame& frame, Write&& write)
    {
        return receiveBytes(encoded(frame), write);
    }
};

using Link = TestLink<s_config>;
using Event = Hdlcpp::Event;

// The frame with a bad FCS
std::vector<uint8_t> corrupted(const Hdlcpp::Frame& frame)
{
    auto bytes { encoded(frame) };
    bytes[bytes.size() - 2] ^= 0x01;
    return bytes;
}

std::vector<uint8_t> joined(const Writes& writes)
{
    std::vector<uint8_t> result;
    for (const auto& part : writes.frames)
        result.insert(result.end(), part.begin(), part.end());
    return result;
}

Hdlcpp::Frame ack(Hdlcpp::Address address, uint8_t sequenceNumber)
{
    return { address, Hdlcpp::FrameType::ReceiveReady, sequenceNumber, {} };
}

Hdlcpp::Frame nack(Hdlcpp::Address address, uint8_t sequenceNumber)
{
    return { address, Hdlcpp::FrameType::Reject, sequenceNumber, {} };
}

const uint8_t s_data { 0x55 };

Hdlcpp::Frame information(Hdlcpp::Address address, uint8_t sequenceNumber)
{
    return { address, Hdlcpp::FrameType::Information, sequenceNumber, { &s_data, 1 } };
}

} // namespace

TEST_CASE("link config", "[core]")
{
    static_assert(Hdlcpp::addressRange<0x10, 0x41>().size() == 50);
    static_assert(Hdlcpp::addressRange<0x10, 0x41>().back() == 0x41);
    static_assert(Hdlcpp::Hdlcpp<s_pair>::isListed(0x02));
    static_assert(!Hdlcpp::Hdlcpp<s_pair>::isListed(0x03));
    static_assert(Hdlcpp::Hdlcpp<s_config>::isListed(Hdlcpp::AddressBroadcast));
    // Another Config is another type: a mismatch is a compile or link error
    static_assert(!std::is_same_v<Link, TestLink<s_pair>>);
    static_assert(sizeof(Hdlcpp::Hdlcpp<s_pair>) < sizeof(Hdlcpp::Hdlcpp<s_config>));
}

// ACKs/NACKs of received frames, duplicates and sequence numbers
TEST_CASE("link receiving", "[core]")
{
    std::array<uint8_t, 16> buffer {};
    Link link { buffer };
    Writes writes;

    const auto receive = [&](const Hdlcpp::Frame& frame) {
        return link.receiveFrame(frame, writes);
    };

    SECTION("I-frames are ACKed, retransmissions are ACKed again but not delivered")
    {
        CHECK(receive(information(Hdlcpp::AddressBroadcast, 1)) == Event::Data);
        CHECK(writes.frames.back() == bytes(frameAck_seq2));
        CHECK(receive(information(Hdlcpp::AddressBroadcast, 1)) == Event::Duplicate);
        CHECK(writes.frames.back() == bytes(frameAck_seq2));
        CHECK(receive(information(Hdlcpp::AddressBroadcast, 2)) == Event::Data);
        CHECK(writes.frames.back() == bytes(frameAck_seq3));
    }

    SECTION("Sequence numbers are per address")
    {
        // Every address counts on its own
        CHECK(receive(information(0x01, 1)) == Event::Data);
        CHECK(receive(information(0x10, 1)) == Event::Data);
        CHECK(receive(information(0x01, 1)) == Event::Duplicate);

        CHECK(link.send(0x01, { &s_data, 1 }, writes) > 0);
        link.release();
        CHECK(link.send(0x10, { &s_data, 1 }, writes) > 0);
        DecodeAll decode;
        decode.push(writes.frames.back());
        CHECK(decode.frames.back().sequenceNumber == 1);
    }

    SECTION("Only the ACK of the outstanding frame from its address counts")
    {
        REQUIRE(link.send(Hdlcpp::AddressBroadcast, { &s_data, 1 }, writes) == sizeof(frameData_seq1));
        CHECK(writes.frames.back() == bytes(frameData_seq1));
        CHECK(link.outstanding());

        CHECK(receive(ack(Hdlcpp::AddressBroadcast, 1)) == Event::None);
        CHECK(receive(ack(0x01, 2)) == Event::None);
        CHECK(link.outstanding());
        CHECK(receive(ack(Hdlcpp::AddressBroadcast, 2)) == Event::Acknowledged);
        CHECK_FALSE(link.outstanding());
        CHECK(receive(ack(Hdlcpp::AddressBroadcast, 2)) == Event::None);
    }

    SECTION("A NACK of nothing outstanding is ignored")
    {
        CHECK(receive(nack(Hdlcpp::AddressBroadcast, 1)) == Event::None);
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        writes.frames.clear();
        CHECK(receive(nack(0x02, 1)) == Event::None);
        CHECK(writes.frames.empty());
    }

    SECTION("Invalid I-frames are NACKed, invalid UI frames are not")
    {
        CHECK(link.receiveBytes(corrupted(information(Hdlcpp::AddressBroadcast, 1)), writes) == Event::Invalid);
        CHECK(writes.frames.back() == bytes(frameNack_seq1));

        writes.frames.clear();
        const Hdlcpp::Frame ui { Hdlcpp::AddressBroadcast, Hdlcpp::FrameType::UnnumberedInformation, 0, {} };
        CHECK(link.receiveBytes(corrupted(ui), writes) == Event::Invalid);
        CHECK(writes.frames.empty());
    }

    SECTION("Overflowed, unfinished and unsupported frames are ignored")
    {
        const std::array<uint8_t, 17> large {};
        CHECK(link.receiveFrame({ 0x01, Hdlcpp::FrameType::Information, 1, large }, writes) == Event::Overflow);
        auto unfinished { encoded(information(0x01, 1)) };
        unfinished.pop_back();
        CHECK(link.receiveBytes(unfinished, writes) == Event::None);
        link.resetReceiver();
        // SABM, a U-frame
        std::vector<uint8_t> sabm { Hdlcpp::FlagSequence, 0x01, 0x2f };
        const uint16_t fcs = Hdlcpp::Detail::fcs16(Hdlcpp::Detail::fcs16(0xffff, 0x01), 0x2f) ^ 0xffff;
        sabm.insert(sabm.end(), { static_cast<uint8_t>(fcs), static_cast<uint8_t>(fcs >> 8), Hdlcpp::FlagSequence });
        CHECK(link.receiveBytes(sabm, writes) == Event::None);
        CHECK(writes.frames.empty());
        // Not received, so not a duplicate
        CHECK(receive(information(0x01, 1)) == Event::Data);
    }

    SECTION("UI frames are delivered without ACK or duplicate check")
    {
        const Hdlcpp::Frame ui { Hdlcpp::AddressBroadcast, Hdlcpp::FrameType::UnnumberedInformation, 0, { &s_data, 1 } };
        CHECK(receive(ui) == Event::Data);
        CHECK(receive(ui) == Event::Data);
        CHECK(writes.frames.empty());
    }

    SECTION("Frames from addresses that aren't listed are ignored")
    {
        TestLink<s_pair> pair { buffer };
        CHECK(pair.receiveFrame(information(0x01, 1), writes) == Event::Data);
        writes.frames.clear();
        CHECK(pair.receiveFrame(information(0x03, 1), writes) == Event::None);
        CHECK(pair.receiveBytes(corrupted(information(0x03, 1)), writes) == Event::Invalid);
        CHECK(pair.receiveFrame({ 0x03, Hdlcpp::FrameType::UnnumberedInformation, 0, { &s_data, 1 } }, writes) == Event::None);
        // Also when it is too large for the read buffer
        const std::array<uint8_t, 17> large {};
        CHECK(pair.receiveFrame({ 0x03, Hdlcpp::FrameType::UnnumberedInformation, 0, large }, writes) == Event::None);
        CHECK(writes.frames.empty());
        // Each listed address keeps its own sequence numbers
        CHECK(pair.receiveFrame(information(0x02, 1), writes) == Event::Data);
        CHECK(pair.receiveFrame(information(0x01, 1), writes) == Event::Duplicate);
    }
}

TEST_CASE("link sending", "[core]")
{
    std::array<uint8_t, 4> chunk {};
    Link link { chunk };
    Writes writes;

    const auto receive = [&](const Hdlcpp::Frame& frame) {
        return link.receiveFrame(frame, writes);
    };

    SECTION("Only listed addresses can be sent to, each with its own sequence numbers")
    {
        TestLink<s_pair> pair { chunk };
        CHECK(pair.send(0x03, { &s_data, 1 }, writes) == -EINVAL);
        CHECK(pair.sendUnnumbered(0x03, { &s_data, 1 }, writes) == -EINVAL);
        CHECK(writes.frames.empty());

        // Sending to the other address doesn't reset the sequence numbers of the first
        const auto sendAndAck = [&](Hdlcpp::Address address, uint8_t sequenceNumber) {
            writes.frames.clear();
            REQUIRE(pair.send(address, { &s_data, 1 }, writes) > 0);
            CHECK(joined(writes) == encoded(information(address, sequenceNumber)));
            CHECK(pair.receiveFrame(ack(address, sequenceNumber + 1), writes) == Event::Acknowledged);
        };
        sendAndAck(0x01, 1);
        sendAndAck(0x02, 1);
        sendAndAck(0x01, 2);
    }

    SECTION("I-frames are written chunk by chunk and ACKed")
    {
        REQUIRE(link.send(Hdlcpp::AddressBroadcast, { &s_data, 1 }, writes) == sizeof(frameData_seq1));
        CHECK(writes.frames.size() == 2);
        CHECK(joined(writes) == bytes(frameData_seq1));
        CHECK(link.outstanding());
        CHECK(receive(ack(Hdlcpp::AddressBroadcast, 2)) == Event::Acknowledged);
        CHECK_FALSE(link.outstanding());
    }

    SECTION("A NACK loses the I-frame: it can't be retransmitted")
    {
        REQUIRE(link.send(Hdlcpp::AddressBroadcast, { &s_data, 1 }, writes) > 0);
        writes.frames.clear();
        CHECK(receive(nack(Hdlcpp::AddressBroadcast, 1)) == Event::Lost);
        CHECK(writes.frames.empty());
        CHECK_FALSE(link.outstanding());
        CHECK(receive(ack(Hdlcpp::AddressBroadcast, 2)) == Event::None);

        // The next one is ACKed as usual
        REQUIRE(link.send(Hdlcpp::AddressBroadcast, { &s_data, 1 }, writes) > 0);
        CHECK(receive(ack(Hdlcpp::AddressBroadcast, 3)) == Event::Acknowledged);
    }

    SECTION("A timeout loses the I-frame")
    {
        CHECK(link.timeout() == Event::None);
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        CHECK(link.timeout() == Event::Lost);
        CHECK_FALSE(link.outstanding());
        CHECK(receive(ack(0x01, 2)) == Event::None);
    }

    SECTION("The next I-frame gives up on the outstanding one")
    {
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        CHECK(receive(ack(0x01, 2)) == Event::None);
        CHECK(receive(ack(0x01, 3)) == Event::Acknowledged);
    }

    SECTION("A failed write uses no sequence number")
    {
        const auto failing = [](std::span<const uint8_t>) { return -EIO; };
        CHECK(link.send(0x01, { &s_data, 1 }, failing) == -EIO);
        CHECK_FALSE(link.outstanding());
        CHECK(link.send(0x01, {}, failing) == -EINVAL);

        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        DecodeAll decode;
        decode.push(joined(writes));
        CHECK(decode.frames.back().sequenceNumber == 1);
    }

    SECTION("A lost I-frame can be resent with its sequence number")
    {
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        const auto sent { joined(writes) };
        CHECK(receive(nack(0x01, 1)) == Event::Lost);

        writes.frames.clear();
        CHECK(link.resend({ &s_data, 1 }, writes) == static_cast<int>(sent.size()));
        CHECK(joined(writes) == sent);
        CHECK(link.outstanding());
        CHECK(receive(ack(0x01, 2)) == Event::Acknowledged);

        // Also after a timeout
        writes.frames.clear();
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        const auto next { joined(writes) };
        CHECK(link.timeout() == Event::Lost);
        writes.frames.clear();
        CHECK(link.resend({ &s_data, 1 }, writes) > 0);
        CHECK(joined(writes) == next);
        CHECK(receive(ack(0x01, 3)) == Event::Acknowledged);
    }

    SECTION("Resend fails once the retries are used, and send() gives them back")
    {
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        CHECK(link.timeout() == Event::Lost);
        REQUIRE(link.resend({ &s_data, 1 }, writes) > 0);
        CHECK(link.timeout() == Event::Lost);
        writes.frames.clear();
        CHECK(link.resend({ &s_data, 1 }, writes) == -ETIME);
        CHECK(writes.frames.empty());
        CHECK_FALSE(link.outstanding());

        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        CHECK(link.timeout() == Event::Lost);
        CHECK(link.resend({ &s_data, 1 }, writes) > 0);
    }

    SECTION("Resend can be given more retries")
    {
        TestLink<s_threeRetries> patient { chunk };
        REQUIRE(patient.send(0x01, { &s_data, 1 }, writes) > 0);
        for (int i = 0; i < 3; i++)
            CHECK(patient.resend({ &s_data, 1 }, writes) > 0);
        CHECK(patient.resend({ &s_data, 1 }, writes) == -ETIME);
    }

    SECTION("A resent I-frame is a duplicate for a receiver that got it")
    {
        std::array<uint8_t, 4> peerChunk {};
        Link peer { peerChunk };
        Writes acks;
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        REQUIRE(link.resend({ &s_data, 1 }, writes) > 0);

        DecodeAll decode;
        decode.push(joined(writes));
        REQUIRE(decode.frames.size() == 2);
        CHECK(peer.receiveFrame(decode.frames[0], acks) == Event::Data);
        CHECK(peer.receiveFrame(decode.frames[1], acks) == Event::Duplicate);
    }

    SECTION("After 7 I-frames given up in a row, a new one is a duplicate (no link reset)")
    {
        std::array<uint8_t, 4> peerChunk {};
        Link peer { peerChunk };
        Writes acks;
        const auto deliver = [&] {
            DecodeAll decode;
            decode.push(joined(writes));
            writes.frames.clear();
            return peer.receiveFrame(decode.frames.back(), acks);
        };

        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        CHECK(deliver() == Event::Data);
        // The next 7 never arrive: N(S) wraps to the last one the peer received
        for (int i = 0; i < 7; i++) {
            REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
            writes.frames.clear();
            link.release();
        }
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        CHECK(deliver() == Event::Duplicate);
    }

    SECTION("Resend needs a sent I-frame and a payload, and fails like send")
    {
        CHECK(link.resend({ &s_data, 1 }, writes) == -EINVAL);
        CHECK(writes.frames.empty());

        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        link.release();
        CHECK(link.resend({}, writes) == -EINVAL);
        CHECK_FALSE(link.outstanding());

        const auto failing = [](std::span<const uint8_t>) { return -EIO; };
        CHECK(link.resend({ &s_data, 1 }, failing) == -EIO);
        CHECK_FALSE(link.outstanding());
    }

    SECTION("UI frames")
    {
        CHECK(link.sendUnnumbered(Hdlcpp::AddressBroadcast, { &s_data, 1 }, writes) == sizeof(frameUnnumbered));
        CHECK(joined(writes) == bytes(frameUnnumbered));
        CHECK_FALSE(link.outstanding());
        CHECK(link.sendUnnumbered(Hdlcpp::AddressBroadcast, {}, writes) == -EINVAL);

        // Also while an I-frame is outstanding: the chunk isn't kept
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        CHECK(link.sendUnnumbered(0x01, { &s_data, 1 }, writes) > 0);
        CHECK(link.outstanding());
    }

    SECTION("An empty chunk is refused")
    {
        Link empty { std::span<uint8_t> {} };
        CHECK(empty.send(0x01, { &s_data, 1 }, writes) == -EINVAL);
        CHECK(empty.sendUnnumbered(0x01, { &s_data, 1 }, writes) == -EINVAL);
        CHECK_FALSE(empty.outstanding());
        CHECK(writes.frames.empty());
    }
}

TEST_CASE("link with a full-size chunk", "[core]")
{
    std::array<uint8_t, Hdlcpp::encodedSizeMax(4)> chunk {};
    TestLink<s_twoRetries> link { chunk };
    Writes writes;

    SECTION("An I-frame and its resends are written whole")
    {
        REQUIRE(link.send(Hdlcpp::AddressBroadcast, { &s_data, 1 }, writes) == sizeof(frameData_seq1));
        CHECK(link.timeout() == Event::Lost);
        CHECK(link.resend({ &s_data, 1 }, writes) == sizeof(frameData_seq1));
        CHECK(link.receiveFrame(nack(Hdlcpp::AddressBroadcast, 1), writes) == Event::Lost);
        CHECK(link.resend({ &s_data, 1 }, writes) == sizeof(frameData_seq1));
        CHECK(writes.frames == std::vector(3, bytes(frameData_seq1)));
        CHECK(link.receiveFrame(ack(Hdlcpp::AddressBroadcast, 2), writes) == Event::Acknowledged);
        CHECK(link.resend({ &s_data, 1 }, writes) == -ETIME);
    }
}

class HdlcppFixture {
    static constexpr uint16_t bufferSize = 64;

public:
    HdlcppFixture()
    {
        hdlcpp = std::make_shared<Hdlcpp::Blocking<s_config>>(
            [this](std::span<uint8_t> buffer) { return transportRead(buffer); },
            [this](std::span<const uint8_t> buffer) { return transportWrite(buffer); },
            hdlcppReadBuffer,
            hdlcppWriteBuffer,
            1 // Use a 1 ms timeout to speed up tests
        );

        // For testing only execute a single iteration instead of blocking
        hdlcpp->close();
    }

    int transportRead(std::span<uint8_t> buffer)
    {
        const auto size { std::min(buffer.size(), readBuffer.size()) };
        std::memcpy(buffer.data(), readBuffer.data(), size);
        readBuffer.erase(readBuffer.begin(), readBuffer.begin() + size);
        return static_cast<int>(size);
    }

    int transportWrite(std::span<const uint8_t> buffer)
    {
        writeBuffer.assign(buffer.begin(), buffer.end());
        return static_cast<int>(writeBuffer.size());
    }

    std::shared_ptr<Hdlcpp::Blocking<s_config>> hdlcpp;
    std::array<uint8_t, bufferSize> hdlcppReadBuffer {};
    std::array<uint8_t, Hdlcpp::encodedSizeMax(bufferSize)> hdlcppWriteBuffer {};
    std::vector<uint8_t> readBuffer;
    std::vector<uint8_t> writeBuffer;
    uint8_t dataBuffer[10];
};

void testBlocking()
{
    HdlcppFixture fixture;
    auto& hdlcpp { fixture.hdlcpp };
    auto& readBuffer { fixture.readBuffer };
    auto& writeBuffer { fixture.writeBuffer };
    auto& dataBuffer { fixture.dataBuffer };

    SECTION("Write with invalid input")
    {
        CHECK(hdlcpp->write(Hdlcpp::AddressBroadcast, { dataBuffer, 0 }) == -EINVAL);
        CHECK(hdlcpp->write(Hdlcpp::AddressBroadcast, {}) == -EINVAL);
        CHECK(hdlcpp->writeUnnumbered(Hdlcpp::AddressBroadcast, {}) == -EINVAL);
    }

    SECTION("Write without an ACK times out after the retries")
    {
        CHECK(hdlcpp->write(Hdlcpp::AddressBroadcast, { &frameData_seq1[3], 1 }) == -ETIME);
        CHECK(writeBuffer == bytes(frameData_seq1));
    }

    SECTION("Write/read with escaped data")
    {
        for (const uint8_t value : { Hdlcpp::FlagSequence, Hdlcpp::ControlEscape }) {
            hdlcpp->writeUnnumbered(Hdlcpp::AddressBroadcast, { &value, 1 });
            CHECK(writeBuffer.size() == (sizeof(frameUnnumbered) + 1));

            readBuffer = writeBuffer;
            CHECK(hdlcpp->read(dataBuffer).size == 1);
            CHECK(dataBuffer[0] == value);
        }
    }

    SECTION("Read with invalid input")
    {
        CHECK(hdlcpp->read({ dataBuffer, 0 }).size == -EINVAL);

        readBuffer = bytes(frameDataInvalid);
        CHECK(hdlcpp->read(dataBuffer).size == -EIO);
        CHECK(writeBuffer == bytes(frameNack_seq1));
    }

    SECTION("Read into a buffer smaller than the payload")
    {
        readBuffer = bytes(frameData_seq1);
        CHECK(hdlcpp->read({ dataBuffer, 0 }).size == -EINVAL);
        const uint8_t data[4] {};
        readBuffer = encoded({ 0x01, Hdlcpp::FrameType::UnnumberedInformation, 0, data });
        CHECK(hdlcpp->read({ dataBuffer, 2 }).size == -EMSGSIZE);
    }

    SECTION("Read of duplicate frames, 2nd discarded but ACKed")
    {
        readBuffer = bytes(frameData_seq1);
        CHECK(hdlcpp->read(dataBuffer).size == 1);
        CHECK(dataBuffer[0] == frameData_seq1[3]);
        CHECK(writeBuffer == bytes(frameAck_seq2));

        writeBuffer.clear();
        readBuffer = bytes(frameData_seq1);
        CHECK(hdlcpp->read(dataBuffer).size == 0);
        CHECK(writeBuffer == bytes(frameAck_seq2));
    }

    SECTION("Read of a frame in two chunks")
    {
        readBuffer.assign(frameData_seq1, frameData_seq1 + 3);
        CHECK(hdlcpp->read(dataBuffer).size == -ENOMSG);
        CHECK(writeBuffer.empty());

        readBuffer.assign(frameData_seq1 + 3, frameData_seq1 + sizeof(frameData_seq1));
        CHECK(hdlcpp->read(dataBuffer).size == 1);
        CHECK(writeBuffer == bytes(frameAck_seq2));
    }

    SECTION("Read of a complete and a partial frame")
    {
        readBuffer = bytes(frameData_seq1);
        readBuffer.insert(readBuffer.end(), frameData_seq2, frameData_seq2 + 3);
        CHECK(hdlcpp->read(dataBuffer).size == 1);
        CHECK(writeBuffer == bytes(frameAck_seq2));

        readBuffer.assign(frameData_seq2 + 3, frameData_seq2 + sizeof(frameData_seq2));
        CHECK(hdlcpp->read(dataBuffer).size == 1);
        CHECK(writeBuffer == bytes(frameAck_seq3));
    }

    SECTION("Read of two complete frames in one transport read")
    {
        readBuffer = bytes(frameData_seq1);
        readBuffer.insert(readBuffer.end(), frameData_seq2, frameData_seq2 + sizeof(frameData_seq2));
        CHECK(hdlcpp->read(dataBuffer).size == 1);
        CHECK(readBuffer.empty());
        CHECK(hdlcpp->read(dataBuffer).size == 1);
        CHECK(writeBuffer == bytes(frameAck_seq3));
    }

    SECTION("UI frames are not ACKed")
    {
        readBuffer = bytes(frameUnnumbered);
        CHECK(hdlcpp->read(dataBuffer).size == 1);
        CHECK(writeBuffer.empty());
        CHECK(hdlcpp->writeUnnumbered(Hdlcpp::AddressBroadcast, { &frameUnnumbered[3], 1 }) == 1);
        CHECK(writeBuffer == bytes(frameUnnumbered));
    }

    SECTION("Lockup scenario")
    {
        // Frames captured from lockup scenario
        const uint8_t frame1[] = { 0x7e, 0xff, 0x12, 0x12, 0x00, 0x00, 0xaf, 0x7e };
        const uint8_t frame2[] = { 0x7e, 0xff, 0x14, 0x4a, 0x07, 0x0a, 0x7e, 0xff, 0x14 };
        const uint8_t frame3[] = { 0x4a, 0x07, 0x0a, 0x01, 0x00, 0x10, 0x01, 0x20, 0x64, 0xca, 0x51, 0x7e };
        const uint8_t frame4[] = { 0x7e, 0xff, 0x16 };
        const uint8_t frame5[] = { 0x4a, 0x07, 0x0a, 0x01, 0x00, 0x10, 0x01, 0x20, 0x64, 0x84 };
        const uint8_t frame6[] = { 0x09, 0x7e };
        const uint8_t frame7[] = { 0x7e, 0xff, 0x21, 0x0c, 0xc0, 0x7e };

        readBuffer = bytes(frame1);
        CHECK(hdlcpp->read(dataBuffer).size == 2);
        readBuffer = bytes(frame2);
        CHECK(hdlcpp->read(dataBuffer).size == -EIO);
        readBuffer = bytes(frame3);
        CHECK(hdlcpp->read(dataBuffer).size == 9);
        readBuffer = bytes(frame4);
        CHECK(hdlcpp->read(dataBuffer).size == -ENOMSG);
        readBuffer = bytes(frame5);
        CHECK(hdlcpp->read(dataBuffer).size == -ENOMSG);
        readBuffer = bytes(frame6);
        CHECK(hdlcpp->read(dataBuffer).size == 9);
        readBuffer = bytes(frame7); // An ACK: nothing for the caller
        CHECK(hdlcpp->read(dataBuffer).size == -ENOMSG);
        // Check that the initial frame can still be decoded successfully
        readBuffer = bytes(frame1);
        CHECK(hdlcpp->read(dataBuffer).size == 2);
    }
}

void testTransportErrors()
{
    std::vector<int> readResults;
    std::vector<uint8_t> readData;
    int writeResult { 0 };
    size_t successfulWrites { SIZE_MAX };
    std::vector<std::vector<uint8_t>> written;

    std::array<uint8_t, 4> readBuffer {};
    std::array<uint8_t, Hdlcpp::encodedSizeMax(2)> writeBuffer {};
    Hdlcpp::Blocking<s_twoRetries> hdlcpp {
        [&](std::span<uint8_t> buffer) {
            const auto result { readResults.empty() ? 0 : readResults.front() };
            if (!readResults.empty())
                readResults.erase(readResults.begin());
            if (result > 0)
                std::copy_n(readData.begin(), result, buffer.begin());
            return result;
        },
        [&](std::span<const uint8_t> buffer) {
            written.emplace_back(buffer.begin(), buffer.end());
            if (written.size() > successfulWrites)
                return -EIO;
            return writeResult == 0 ? static_cast<int>(buffer.size()) : writeResult;
        },
        readBuffer,
        writeBuffer,
        1,
    };
    hdlcpp.close();
    uint8_t data[8] {};

    SECTION("Transport read errors and end of stream are returned")
    {
        readResults = { -EIO };
        CHECK(hdlcpp.read(data).size == -EIO);
        readResults = { 0 };
        CHECK(hdlcpp.read(data).size == 0);
    }

    SECTION("A payload larger than the read buffer is dropped")
    {
        readData = encoded({ 0x01, Hdlcpp::FrameType::Information, 1, { data, 5 } });
        readResults = { static_cast<int>(readData.size()) };
        CHECK(hdlcpp.read(data).size == -EMSGSIZE);
        CHECK(written.empty()); // Not ACKed: it was not received
    }

    SECTION("An ACK while not writing is ignored")
    {
        readData = bytes(frameAck_seq2);
        readResults = { static_cast<int>(readData.size()) };
        CHECK(hdlcpp.read(data).size == -ENOMSG);
    }

    SECTION("Unsupported frames are ignored")
    {
        // SABM (U-frame) and RNR (S-frame): RNR is taken as a NACK, so it is ignored when idle too
        for (const uint8_t control : { 0x2f, 0x05 }) {
            readData = { Hdlcpp::FlagSequence, 0x01, control };
            uint16_t fcs { 0xffff };
            fcs = Hdlcpp::Detail::fcs16(Hdlcpp::Detail::fcs16(fcs, 0x01), control) ^ 0xffff;
            readData.insert(readData.end(), { static_cast<uint8_t>(fcs), static_cast<uint8_t>(fcs >> 8), Hdlcpp::FlagSequence });
            readResults = { static_cast<int>(readData.size()) };
            CHECK(hdlcpp.read(data).size == -ENOMSG);
            CHECK(written.empty());
        }
    }

    // Fits encodedSizeMax(2) unless escaped
    std::fill_n(data, 6, Hdlcpp::FlagSequence);
    SECTION("Writes of any size go through the chunk, retransmissions too")
    {
        CHECK(hdlcpp.write(0x01, { data, 6 }) == -ETIME);
        CHECK(hdlcpp.writeUnnumbered(0x01, { data, 6 }) == 6);

        std::vector<uint8_t> bytes;
        for (const auto& part : written)
            bytes.insert(bytes.end(), part.begin(), part.end());
        DecodeAll decode;
        decode.push(bytes);
        REQUIRE(decode.frames.size() == 4); // The I-frame 3 times, the UI frame
        for (const auto& payload : decode.payloads)
            CHECK(payload == std::vector<uint8_t>(6, Hdlcpp::FlagSequence));
        CHECK(decode.frames[0].sequenceNumber == decode.frames[2].sequenceNumber);
    }

    SECTION("Transport write errors are returned without retries")
    {
        writeResult = -EIO;
        CHECK(hdlcpp.write(0x01, { data, 1 }) == -EIO);
        CHECK(written.size() == 1);
        CHECK(hdlcpp.writeUnnumbered(0x01, { data, 1 }) == -EIO);
        writeResult = -1;
        CHECK(hdlcpp.write(0x01, { data, 1 }) == -1);
    }

    SECTION("A transport error while retransmitting is returned")
    {
        successfulWrites = 1;
        CHECK(hdlcpp.write(0x01, { data, 1 }) == -EIO);
        CHECK(written.size() == 2);
    }

    SECTION("Without an ACK, write retries with the same frame")
    {
        CHECK(hdlcpp.write(0x01, { data, 1 }) == -ETIME);
        REQUIRE(written.size() == 3);
        CHECK(written[0] == written[1]);
        CHECK(written[1] == written[2]);

        // The next write uses the next sequence number
        CHECK(hdlcpp.write(0x01, { data, 1 }) == -ETIME);
        CHECK(written[3] != written[0]);
    }
}

void testWithoutWriteTimeout()
{
    std::vector<std::vector<uint8_t>> written;
    std::array<uint8_t, 4> readBuffer {};
    std::array<uint8_t, Hdlcpp::encodedSizeMax(4)> writeBuffer {};
    const auto hdlcpp { std::make_unique<Hdlcpp::Blocking<s_config>>(
        [](std::span<uint8_t>) { return 0; },
        [&](std::span<const uint8_t> buffer) {
            written.emplace_back(buffer.begin(), buffer.end());
            return static_cast<int>(buffer.size());
        },
        readBuffer, writeBuffer, 0) };

    const uint8_t data { 0x55 };
    CHECK(hdlcpp->write(Hdlcpp::AddressBroadcast, { &data, 1 }) == 1);
    CHECK(written == std::vector<std::vector<uint8_t>> { bytes(frameData_seq1) });
}

namespace {

// One direction of a byte stream between two threads, optionally corrupting bytes
class Pipe {
public:
    int read(std::span<uint8_t> buffer)
    {
        std::unique_lock lock(m_mutex);
        m_condition.wait(lock, [this] { return !m_data.empty() || m_closed; });
        if (m_data.empty())
            return 0;

        const auto size { std::min(buffer.size(), m_data.size()) };
        std::copy_n(m_data.begin(), size, buffer.begin());
        m_data.erase(m_data.begin(), m_data.begin() + static_cast<ptrdiff_t>(size));
        return static_cast<int>(size);
    }

    int write(std::span<const uint8_t> buffer)
    {
        {
            std::lock_guard lock(m_mutex);
            for (auto byte : buffer) {
                if (m_corruption && m_distribution(m_random) < m_corruption)
                    byte ^= 0x01;
                m_data.push_back(byte);
            }
        }
        m_condition.notify_all();
        return static_cast<int>(buffer.size());
    }

    void close()
    {
        {
            std::lock_guard lock(m_mutex);
            m_closed = true;
        }
        m_condition.notify_all();
    }

    void corrupt(double probability)
    {
        m_corruption = probability;
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_condition;
    std::vector<uint8_t> m_data;
    bool m_closed { false };
    double m_corruption { 0 };
    std::mt19937 m_random { 42 };
    std::uniform_real_distribution<double> m_distribution { 0, 1 };
};

// A Hdlcpp instance with its own reader thread, collecting what it receives. With a small write
// buffer it writes its frames in pieces, interleaved with the ACKs of its reader.
template <size_t WriteBufferSize, Hdlcpp::Config Configuration>
class Station {
public:
    Station(Pipe& in, Pipe& out, uint16_t writeTimeout)
        : m_hdlcpp(
              [&in](std::span<uint8_t> buffer) { return in.read(buffer); },
              [&out](std::span<const uint8_t> buffer) { return out.write(buffer); },
              m_readBuffer, m_writeBuffer, writeTimeout)
        , m_reader([this] { readLoop(); })
    {
    }

    ~Station()
    {
        stop();
    }

    // Closes the reader: call after closing the input pipe
    void stop()
    {
        if (m_reader.joinable()) {
            m_stopping = true;
            m_hdlcpp.close();
            m_reader.join();
        }
    }

    Hdlcpp::Blocking<s_config>& hdlcpp()
    {
        return m_hdlcpp;
    }

    std::map<Hdlcpp::Address, std::vector<std::vector<uint8_t>>> received()
    {
        std::lock_guard lock(m_mutex);
        return m_received;
    }

private:
    void readLoop()
    {
        std::array<uint8_t, 16> buffer {};
        for (;;) {
            const auto response { m_hdlcpp.read(buffer) };
            if (response.size > 0) {
                std::lock_guard lock(m_mutex);
                m_received[response.address].emplace_back(buffer.begin(), buffer.begin() + response.size);
            } else if ((response.size == 0) && m_stopping) {
                // The input pipe is closed (or a duplicate came in after the last write)
                return;
            }
        }
    }

    std::array<uint8_t, 16> m_readBuffer {};
    std::array<uint8_t, WriteBufferSize> m_writeBuffer {};
    Hdlcpp::Blocking<s_config> m_hdlcpp;
    std::mutex m_mutex;
    std::map<Hdlcpp::Address, std::vector<std::vector<uint8_t>>> m_received;
    std::atomic<bool> m_stopping { false };
    std::thread m_reader;
};

std::vector<uint8_t> message(uint8_t writer, uint16_t index)
{
    return { writer, static_cast<uint8_t>(index >> 8), static_cast<uint8_t>(index) };
}

} // namespace

template <size_t WriteBufferSize>
void testBetweenTwoThreads()
{
    Pipe aToB, bToA;
    auto a { std::make_unique<Station<WriteBufferSize, s_threeRetries>>(bToA, aToB, 200) };
    auto b { std::make_unique<Station<WriteBufferSize, s_threeRetries>>(aToB, bToA, 200) };

    const auto stop = [&] {
        aToB.close();
        bToA.close();
        a->stop();
        b->stop();
    };

    SECTION("I-frames and UI frames in both directions")
    {
        for (uint8_t i = 1; i <= 5; i++) {
            CHECK(a->hdlcpp().write(0x01, { &i, 1 }) == 1);
            CHECK(b->hdlcpp().writeUnnumbered(0x02, { &i, 1 }) == 1);
        }
        stop();

        CHECK(b->received()[0x01] == std::vector<std::vector<uint8_t>> { { 1 }, { 2 }, { 3 }, { 4 }, { 5 } });
        CHECK(a->received()[0x02] == std::vector<std::vector<uint8_t>> { { 1 }, { 2 }, { 3 }, { 4 }, { 5 } });
    }

    SECTION("Concurrent writers on both sides, one address each")
    {
        constexpr uint8_t writers { 4 };
        constexpr uint16_t messages { 50 };
        std::vector<std::thread> threads;
        std::atomic<int> failures { 0 };

        for (uint8_t writer = 0; writer < writers; writer++) {
            threads.emplace_back([&, writer] {
                auto& station { (writer % 2) ? *b : *a };
                for (uint16_t i = 0; i < messages; i++) {
                    const auto data { message(writer, i) };
                    // Mix I-frames and UI frames: both share the write buffer
                    const auto result { (i % 5 == 0) ? station.hdlcpp().writeUnnumbered(writer, data) : station.hdlcpp().write(writer, data) };
                    if (result != static_cast<int>(data.size()))
                        failures++;
                }
            });
        }
        for (auto& thread : threads)
            thread.join();
        stop();

        CHECK(failures == 0);
        for (uint8_t writer = 0; writer < writers; writer++) {
            auto received { ((writer % 2) ? a : b)->received()[writer] };
            REQUIRE(received.size() == messages);
            for (uint16_t i = 0; i < messages; i++)
                CHECK(received[i] == message(writer, i));
        }
    }

    SECTION("Writers to the same address are serialized")
    {
        // Catch isn't thread safe: count in the threads, check here
        std::vector<std::thread> threads;
        std::atomic<int> failures { 0 };
        for (uint8_t writer = 0; writer < 3; writer++) {
            threads.emplace_back([&, writer] {
                for (uint16_t i = 0; i < 20; i++)
                    if (a->hdlcpp().write(0x01, message(writer, i)) != 3)
                        failures++;
            });
        }
        for (auto& thread : threads)
            thread.join();
        stop();

        CHECK(failures == 0);

        // No frame was taken as a duplicate of another writer's frame
        const auto received { b->received()[0x01] };
        CHECK(received.size() == 60);
        for (uint8_t writer = 0; writer < 3; writer++) {
            uint16_t next { 0 };
            for (const auto& data : received) {
                if (data[0] != writer)
                    continue;
                CHECK(data == message(writer, next));
                next++;
            }
            CHECK(next == 20);
        }
    }
}

template <size_t WriteBufferSize>
void testCorruptingLink()
{
    // Corrupted data, ACK and NACK frames make the writer retransmit, and corrupted ACKs make the
    // receiver get duplicates: every message must still arrive once and in order
    Pipe aToB, bToA;
    aToB.corrupt(0.01);
    bToA.corrupt(0.01);
    auto a { std::make_unique<Station<WriteBufferSize, s_manyRetries>>(bToA, aToB, 20) };
    auto b { std::make_unique<Station<WriteBufferSize, s_manyRetries>>(aToB, bToA, 20) };

    constexpr uint16_t messages { 200 };
    std::vector<std::vector<uint8_t>> sent;
    std::thread reverse([&] {
        for (uint16_t i = 0; i < messages / 4; i++)
            b->hdlcpp().write(0x02, message(2, i));
    });
    for (uint16_t i = 0; i < messages; i++) {
        const auto data { message(1, i) };
        if (a->hdlcpp().write(0x01, data) == static_cast<int>(data.size()))
            sent.push_back(data);
    }
    reverse.join();

    aToB.close();
    bToA.close();
    a->stop();
    b->stop();

    // A write only fails if every retry was lost: the frame may still have arrived
    const auto received { b->received()[0x01] };
    CHECK(sent.size() > messages * 9 / 10);
    CHECK(received.size() >= sent.size());
    auto it { received.begin() };
    for (const auto& data : sent) {
        it = std::find(it, received.end(), data);
        CHECK(it != received.end());
    }
    for (size_t i = 1; i < received.size(); i++)
        CHECK(received[i - 1] < received[i]);
}

void testScriptedPeer()
{
    // The peer answers every I-frame with the given S-frames, so the writer sees exactly them
    Pipe toPeer, fromPeer;
    std::vector<Hdlcpp::Frame> answers;
    std::vector<std::vector<uint8_t>> frames;
    std::mutex mutex;

    std::array<uint8_t, 16> readBuffer {};
    std::array<uint8_t, Hdlcpp::encodedSizeMax(16)> writeBuffer {};
    Hdlcpp::Blocking<s_twoRetries> hdlcpp {
        [&](std::span<uint8_t> buffer) { return fromPeer.read(buffer); },
        [&](std::span<const uint8_t> buffer) {
            std::lock_guard lock(mutex);
            frames.emplace_back(buffer.begin(), buffer.end());
            if (!answers.empty()) {
                fromPeer.write(encoded(answers.front()));
                answers.erase(answers.begin());
            }
            return static_cast<int>(buffer.size());
        },
        readBuffer,
        writeBuffer,
        500,
    };
    std::thread reader([&] {
        std::array<uint8_t, 16> buffer {};
        while (hdlcpp.read(buffer).size != 0) { }
    });

    const uint8_t data { 0x55 };
    const auto answer = [](Hdlcpp::FrameType type, uint8_t sequenceNumber, Hdlcpp::Address address = 0x01) {
        return Hdlcpp::Frame { address, type, sequenceNumber, {} };
    };

    SECTION("A NACK makes the writer retransmit at once")
    {
        answers = { answer(Hdlcpp::FrameType::Reject, 1), answer(Hdlcpp::FrameType::ReceiveReady, 2) };
        const auto start { std::chrono::steady_clock::now() };
        CHECK(hdlcpp.write(0x01, { &data, 1 }) == 1);
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(250));
        CHECK(frames.size() == 2);
    }

    SECTION("ACKs of another frame or address don't complete a write")
    {
        answers = {
            answer(Hdlcpp::FrameType::ReceiveReady, 1), // N(R) of the previous frame
            answer(Hdlcpp::FrameType::ReceiveReady, 2, 0x02), // Another address
            answer(Hdlcpp::FrameType::ReceiveReady, 2),
        };
        CHECK(hdlcpp.write(0x01, { &data, 1 }) == 1);
        CHECK(frames.size() == 3);
    }

    SECTION("NACKs on every try fail the write")
    {
        answers = std::vector(3, answer(Hdlcpp::FrameType::Reject, 1));
        CHECK(hdlcpp.write(0x01, { &data, 1 }) == -ETIME);
        CHECK(frames.size() == 3);
    }

    fromPeer.close();
    hdlcpp.close();
    reader.join();
}

TEST_CASE("hdlcpp", "[blocking]")
{
    testBlocking();
}

TEST_CASE("hdlcpp transport and buffer errors", "[blocking]")
{
    testTransportErrors();
}

TEST_CASE("hdlcpp read of a payload larger than the buffer", "[blocking]")
{
    // An I-frame too large for read()'s buffer, then a UI frame: both in one transport read
    const uint8_t large[4] {};
    auto stream { encoded({ 0x01, Hdlcpp::FrameType::Information, 1, large }) };
    const auto ui { encoded({ 0x01, Hdlcpp::FrameType::UnnumberedInformation, 0, { &s_data, 1 } }) };
    stream.insert(stream.end(), ui.begin(), ui.end());

    std::array<uint8_t, 8> readBuffer {};
    std::array<uint8_t, Hdlcpp::encodedSizeMax(4)> writeBuffer {};
    Writes writes;
    Hdlcpp::Blocking<s_config> hdlcpp {
        [&](std::span<uint8_t> buffer) {
            const auto size { std::min(buffer.size(), stream.size()) };
            std::copy_n(stream.begin(), size, buffer.begin());
            stream.erase(stream.begin(), stream.begin() + static_cast<std::ptrdiff_t>(size));
            return static_cast<int>(size);
        },
        [&](std::span<const uint8_t> buffer) { return writes(buffer); },
        readBuffer,
        writeBuffer,
    };

    // Not closed: read() must not move on to the next frame
    uint8_t data[2] {};
    const auto tooLarge { hdlcpp.read(data) };
    CHECK(tooLarge.size == -EMSGSIZE);
    CHECK(tooLarge.address == 0x01);
    REQUIRE(writes.frames.size() == 1); // It was received: ACKed
    CHECK(writes.frames.front() == encoded(ack(0x01, 2)));
    CHECK(hdlcpp.read(data).size == 1);
}

TEST_CASE("hdlcpp without write timeout", "[blocking]")
{
    testWithoutWriteTimeout();
}

TEST_CASE("hdlcpp between two threads", "[blocking][threads]")
{
    testBetweenTwoThreads<Hdlcpp::encodedSizeMax(16)>();
}

TEST_CASE("hdlcpp between two threads, small write buffer", "[blocking][threads]")
{
    testBetweenTwoThreads<4>();
}

TEST_CASE("hdlcpp over a corrupting link", "[blocking][threads]")
{
    testCorruptingLink<Hdlcpp::encodedSizeMax(16)>();
}

TEST_CASE("hdlcpp over a corrupting link, small write buffer", "[blocking][threads]")
{
    testCorruptingLink<4>();
}

TEST_CASE("hdlcpp with a scripted peer", "[blocking][threads]")
{
    testScriptedPeer();
}
