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

namespace {

using ChunkedLink = Hdlcpp::Link<Hdlcpp::Mode::Chunked>;
using BufferedLink = Hdlcpp::Link<Hdlcpp::Mode::Buffered>;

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

TEST_CASE("link template arguments", "[core]")
{
    static_assert(ChunkedLink::MaxAddresses == HDLCPP_MAX_ADDRESSES);
    static_assert(BufferedLink::MaxAddresses == HDLCPP_MAX_ADDRESSES);
    static_assert(Hdlcpp::Link<Hdlcpp::Mode::Buffered, 1>::MaxAddresses == 1);
    static_assert(ChunkedLink::mode == Hdlcpp::Mode::Chunked);
    static_assert(BufferedLink::mode == Hdlcpp::Mode::Buffered);
    // Another address count is another type: a mismatch is a compile or link error
    static_assert(!std::is_same_v<BufferedLink, Hdlcpp::Link<Hdlcpp::Mode::Buffered, HDLCPP_MAX_ADDRESSES + 1>>);
    static_assert(sizeof(Hdlcpp::Link<Hdlcpp::Mode::Chunked, 1>) < sizeof(Hdlcpp::Link<Hdlcpp::Mode::Chunked, 16>));
}

// What both modes share: ACKs/NACKs of received frames, duplicates and sequence numbers
TEST_CASE("link receiving", "[core]")
{
    std::array<uint8_t, 16> buffer {};
    BufferedLink link { buffer };
    Writes writes;

    const auto receive = [&](const Hdlcpp::Frame& frame) {
        return link.receive(Hdlcpp::DecodeResult::Complete, frame, writes);
    };
    using Event = BufferedLink::Event;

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
        // As sent by the Linux FEP driver: every address counts on its own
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
        CHECK(link.receive(Hdlcpp::DecodeResult::Invalid, information(Hdlcpp::AddressBroadcast, 1), writes) == Event::None);
        CHECK(writes.frames.back() == bytes(frameNack_seq1));

        writes.frames.clear();
        const Hdlcpp::Frame ui { Hdlcpp::AddressBroadcast, Hdlcpp::FrameType::UnnumberedInformation, 0, {} };
        CHECK(link.receive(Hdlcpp::DecodeResult::Invalid, ui, writes) == Event::None);
        CHECK(writes.frames.empty());
    }

    SECTION("Overflowed and unsupported frames are ignored")
    {
        CHECK(link.receive(Hdlcpp::DecodeResult::Overflow, information(0x01, 1), writes) == Event::None);
        CHECK(link.receive(Hdlcpp::DecodeResult::Incomplete, information(0x01, 1), writes) == Event::None);
        CHECK(receive({ 0x01, Hdlcpp::FrameType::Unknown, 0, {} }) == Event::None);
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

    SECTION("More addresses than tracked forget the oldest")
    {
        constexpr auto max { BufferedLink::MaxAddresses };
        for (Hdlcpp::Address address = 0; address <= max; address++)
            CHECK(receive(information(address, 1)) == Event::Data);

        // Address 0 was forgotten for address max, the others are still tracked
        CHECK(receive(information(1, 1)) == Event::Duplicate);
        CHECK(receive(information(max, 1)) == Event::Duplicate);
        CHECK(receive(information(0, 1)) == Event::Data);
        // Address 1 is the next one forgotten, for address 0
        CHECK(receive(information(1, 1)) == Event::Data);
    }

    SECTION("A single address link")
    {
        Hdlcpp::Link<Hdlcpp::Mode::Chunked, 1> single { buffer };
        using SingleEvent = decltype(single)::Event;
        CHECK(single.receive(Hdlcpp::DecodeResult::Complete, information(0x01, 1), writes) == SingleEvent::Data);
        CHECK(single.receive(Hdlcpp::DecodeResult::Complete, information(0x01, 1), writes) == SingleEvent::Duplicate);
        CHECK(single.receive(Hdlcpp::DecodeResult::Complete, information(0x02, 1), writes) == SingleEvent::Data);
        // Address 0x01 was forgotten
        CHECK(single.receive(Hdlcpp::DecodeResult::Complete, information(0x01, 1), writes) == SingleEvent::Data);
    }
}

TEST_CASE("link chunked", "[core][chunked]")
{
    std::array<uint8_t, 4> chunk {};
    ChunkedLink link { chunk };
    Writes writes;
    using Event = ChunkedLink::Event;

    const auto receive = [&](const Hdlcpp::Frame& frame) {
        return link.receive(Hdlcpp::DecodeResult::Complete, frame, writes);
    };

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
        ChunkedLink empty { std::span<uint8_t> {} };
        CHECK(empty.send(0x01, { &s_data, 1 }, writes) == -EINVAL);
        CHECK(empty.sendUnnumbered(0x01, { &s_data, 1 }, writes) == -EINVAL);
        CHECK_FALSE(empty.outstanding());
        CHECK(writes.frames.empty());
    }
}

TEST_CASE("link buffered", "[core][buffered]")
{
    std::array<uint8_t, Hdlcpp::encodedSizeMax(4)> buffer {};
    BufferedLink link { buffer, 2 };
    Writes writes;
    using Event = BufferedLink::Event;

    const auto receive = [&](const Hdlcpp::Frame& frame) {
        return link.receive(Hdlcpp::DecodeResult::Complete, frame, writes);
    };

    SECTION("An I-frame is written whole and ACKed")
    {
        REQUIRE(link.send(Hdlcpp::AddressBroadcast, { &s_data, 1 }, writes) == sizeof(frameData_seq1));
        CHECK(writes.frames == std::vector<std::vector<uint8_t>> { bytes(frameData_seq1) });
        CHECK(receive(ack(Hdlcpp::AddressBroadcast, 2)) == Event::Acknowledged);
        CHECK_FALSE(link.outstanding());
    }

    SECTION("NACKs retransmit the I-frame until the retries are used")
    {
        REQUIRE(link.send(Hdlcpp::AddressBroadcast, { &s_data, 1 }, writes) > 0);
        CHECK(receive(nack(Hdlcpp::AddressBroadcast, 5)) == Event::Retransmitted);
        CHECK(receive(nack(Hdlcpp::AddressBroadcast, 1)) == Event::Retransmitted);
        CHECK(writes.frames == std::vector(3, bytes(frameData_seq1)));
        CHECK(link.outstanding());

        CHECK(receive(nack(Hdlcpp::AddressBroadcast, 1)) == Event::Failed);
        CHECK(writes.frames.size() == 3);
        CHECK_FALSE(link.outstanding());
    }

    SECTION("Timeouts retransmit the I-frame until the retries are used")
    {
        CHECK(link.timeout(writes) == Event::None);
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        CHECK(link.timeout(writes) == Event::Retransmitted);
        CHECK(receive(nack(0x01, 1)) == Event::Retransmitted);
        CHECK(link.timeout(writes) == Event::Failed);
        CHECK(writes.frames.size() == 3);
        CHECK(writes.frames[0] == writes.frames[2]);
        CHECK(link.timeout(writes) == Event::None);
    }

    SECTION("The retries start over for every I-frame")
    {
        for (uint8_t sequenceNumber = 1; sequenceNumber <= 3; sequenceNumber++) {
            REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
            CHECK(link.timeout(writes) == Event::Retransmitted);
            CHECK(link.timeout(writes) == Event::Retransmitted);
            CHECK(receive(ack(0x01, (sequenceNumber + 1) & 0x7)) == Event::Acknowledged);
        }
    }

    SECTION("A retransmission after the ACK is a duplicate for the receiver")
    {
        std::array<uint8_t, Hdlcpp::encodedSizeMax(4)> peerBuffer {};
        BufferedLink peer { peerBuffer };
        Writes acks;
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        REQUIRE(link.timeout(writes) == Event::Retransmitted);

        DecodeAll decode;
        decode.push(joined(writes));
        REQUIRE(decode.frames.size() == 2);
        CHECK(peer.receive(Hdlcpp::DecodeResult::Complete, decode.frames[0], acks) == Event::Data);
        CHECK(peer.receive(Hdlcpp::DecodeResult::Complete, decode.frames[1], acks) == Event::Duplicate);
        CHECK(acks.frames[0] == acks.frames[1]);
    }

    SECTION("One I-frame at a time: the write buffer holds it")
    {
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        CHECK(link.send(0x01, { &s_data, 1 }, writes) == -EBUSY);
        CHECK(link.sendUnnumbered(0x01, { &s_data, 1 }, writes) == -EBUSY);
        CHECK(writes.frames.size() == 1);

        link.release();
        CHECK(receive(ack(0x01, 2)) == Event::None);
        CHECK(link.send(0x01, { &s_data, 1 }, writes) > 0);
    }

    SECTION("A failed write uses no sequence number")
    {
        const auto failing = [](std::span<const uint8_t>) { return -EIO; };
        CHECK(link.send(0x01, { &s_data, 1 }, failing) == -EIO);
        CHECK_FALSE(link.outstanding());

        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        DecodeAll decode;
        decode.push(writes.frames.back());
        CHECK(decode.frames.back().sequenceNumber == 1);
    }

    SECTION("A failed retransmission fails the I-frame")
    {
        REQUIRE(link.send(0x01, { &s_data, 1 }, writes) > 0);
        CHECK(link.timeout([](std::span<const uint8_t>) { return 0; }) == Event::Failed);
        CHECK_FALSE(link.outstanding());
    }

    SECTION("Frames larger than the write buffer and empty payloads are refused")
    {
        // Fits encodedSizeMax(4) unless escaped
        std::array<uint8_t, 8> data {};
        data.fill(Hdlcpp::FlagSequence);
        CHECK(link.send(0x01, data, writes) == -EMSGSIZE);
        CHECK(link.sendUnnumbered(0x01, data, writes) == -EMSGSIZE);
        CHECK(link.send(0x01, {}, writes) == -EINVAL);
        CHECK(link.sendUnnumbered(0x01, {}, writes) == -EINVAL);
        CHECK(writes.frames.empty());
        CHECK_FALSE(link.outstanding());
    }

    SECTION("UI frames")
    {
        CHECK(link.sendUnnumbered(Hdlcpp::AddressBroadcast, { &s_data, 1 }, writes) == sizeof(frameUnnumbered));
        CHECK(writes.frames == std::vector<std::vector<uint8_t>> { bytes(frameUnnumbered) });
        CHECK_FALSE(link.outstanding());
        CHECK(link.sendUnnumbered(Hdlcpp::AddressBroadcast, { &s_data, 1 }, [](std::span<const uint8_t>) { return -EIO; }) == -EIO);
    }

    SECTION("Without retries the first NACK fails the I-frame")
    {
        BufferedLink once { buffer, 0 };
        REQUIRE(once.send(0x01, { &s_data, 1 }, writes) > 0);
        CHECK(once.receive(Hdlcpp::DecodeResult::Complete, nack(0x01, 1), writes) == Event::Failed);
        CHECK(writes.frames.size() == 1);
    }
}

