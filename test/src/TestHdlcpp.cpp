#include <catch.hpp>

#include "Hdlcpp.hpp"

#include <cstring>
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

TEST_CASE("link", "[core]")
{
    Hdlcpp::Link<2> link;
    Writes writes;
    std::array<uint8_t, 16> buffer {};
    const uint8_t data { 0x55 };

    const auto receive = [&](const Hdlcpp::Frame& frame) {
        return link.receive(Hdlcpp::DecodeResult::Complete, frame, writes);
    };
    const auto ack = [](Hdlcpp::Address address, uint8_t sequenceNumber) {
        return Hdlcpp::Frame { address, Hdlcpp::FrameType::ReceiveReady, sequenceNumber, {} };
    };
    const auto information = [&data](Hdlcpp::Address address, uint8_t sequenceNumber) {
        return Hdlcpp::Frame { address, Hdlcpp::FrameType::Information, sequenceNumber, { &data, 1 } };
    };

    SECTION("I-frames are ACKed, retransmissions are ACKed again but not delivered")
    {
        CHECK(receive(information(Hdlcpp::AddressBroadcast, 1)) == decltype(link)::Event::Data);
        CHECK(writes.frames.back() == bytes(frameAck_seq2));
        CHECK(receive(information(Hdlcpp::AddressBroadcast, 1)) == decltype(link)::Event::Duplicate);
        CHECK(writes.frames.back() == bytes(frameAck_seq2));
        CHECK(receive(information(Hdlcpp::AddressBroadcast, 2)) == decltype(link)::Event::Data);
        CHECK(writes.frames.back() == bytes(frameAck_seq3));
    }

    SECTION("Sequence numbers are per address")
    {
        // As sent by the Linux FEP driver: every address counts on its own
        CHECK(receive(information(0x01, 1)) == decltype(link)::Event::Data);
        CHECK(receive(information(0x10, 1)) == decltype(link)::Event::Data);
        CHECK(receive(information(0x01, 1)) == decltype(link)::Event::Duplicate);

        CHECK(link.encodeInformation(0x01, { &data, 1 }, buffer) > 0);
        CHECK(link.encodeInformation(0x10, { &data, 1 }, buffer) > 0);
        DecodeAll decode;
        decode.push({ buffer.begin(), buffer.end() });
        CHECK(decode.frames.back().sequenceNumber == 1);
    }

    SECTION("Only the ACK of the outstanding frame from its address counts")
    {
        REQUIRE(link.encodeInformation(Hdlcpp::AddressBroadcast, { &data, 1 }, buffer) == sizeof(frameData_seq1));
        CHECK(std::memcmp(buffer.data(), frameData_seq1, sizeof(frameData_seq1)) == 0);
        CHECK(link.outstanding());

        CHECK(receive(ack(Hdlcpp::AddressBroadcast, 1)) == decltype(link)::Event::None);
        CHECK(receive(ack(0x01, 2)) == decltype(link)::Event::None);
        CHECK(link.outstanding());
        CHECK(receive(ack(Hdlcpp::AddressBroadcast, 2)) == decltype(link)::Event::Acknowledged);
        CHECK_FALSE(link.outstanding());
        CHECK(receive(ack(Hdlcpp::AddressBroadcast, 2)) == decltype(link)::Event::None);
    }

    SECTION("NACK of the outstanding frame")
    {
        CHECK(receive({ Hdlcpp::AddressBroadcast, Hdlcpp::FrameType::Reject, 1, {} }) == decltype(link)::Event::None);
        REQUIRE(link.encodeInformation(Hdlcpp::AddressBroadcast, { &data, 1 }, buffer) > 0);
        CHECK(receive({ Hdlcpp::AddressBroadcast, Hdlcpp::FrameType::Reject, 5, {} }) == decltype(link)::Event::Rejected);
        CHECK(link.outstanding());
    }

    SECTION("Invalid I-frames are NACKed, invalid UI frames are not")
    {
        CHECK(link.receive(Hdlcpp::DecodeResult::Invalid, information(Hdlcpp::AddressBroadcast, 1), writes) == decltype(link)::Event::None);
        CHECK(writes.frames.back() == bytes(frameNack_seq1));

        writes.frames.clear();
        const Hdlcpp::Frame ui { Hdlcpp::AddressBroadcast, Hdlcpp::FrameType::UnnumberedInformation, 0, {} };
        CHECK(link.receive(Hdlcpp::DecodeResult::Invalid, ui, writes) == decltype(link)::Event::None);
        CHECK(writes.frames.empty());
    }

    SECTION("UI frames are delivered without ACK or duplicate check")
    {
        const Hdlcpp::Frame ui { Hdlcpp::AddressBroadcast, Hdlcpp::FrameType::UnnumberedInformation, 0, { &data, 1 } };
        CHECK(receive(ui) == decltype(link)::Event::Data);
        CHECK(receive(ui) == decltype(link)::Event::Data);
        CHECK(writes.frames.empty());
        CHECK(link.encodeUnnumbered(Hdlcpp::AddressBroadcast, { &data, 1 }, buffer) == sizeof(frameUnnumbered));
        CHECK_FALSE(link.outstanding());
    }

    SECTION("More addresses than tracked forget the oldest")
    {
        CHECK(receive(information(0x01, 1)) == decltype(link)::Event::Data);
        CHECK(receive(information(0x02, 1)) == decltype(link)::Event::Data);
        CHECK(receive(information(0x03, 1)) == decltype(link)::Event::Data);
        CHECK(receive(information(0x02, 1)) == decltype(link)::Event::Duplicate);
        CHECK(receive(information(0x01, 1)) == decltype(link)::Event::Data);
    }

    SECTION("Empty payloads are refused")
    {
        CHECK(link.encodeInformation(0x01, {}, buffer) == -EINVAL);
        CHECK(link.encodeUnnumbered(0x01, {}, buffer) == -EINVAL);
        CHECK(link.encodeInformation(0x01, { &data, 1 }, std::span(buffer).first(4)) == -EMSGSIZE);
        CHECK_FALSE(link.outstanding());
    }
}

class HdlcppFixture {
    static constexpr uint16_t bufferSize = 64;

public:
    HdlcppFixture()
    {
        hdlcpp = std::make_shared<Hdlcpp::Hdlcpp>(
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

    std::shared_ptr<Hdlcpp::Hdlcpp> hdlcpp;
    std::array<uint8_t, bufferSize> hdlcppReadBuffer {};
    std::array<uint8_t, Hdlcpp::encodedSizeMax(bufferSize)> hdlcppWriteBuffer {};
    std::vector<uint8_t> readBuffer;
    std::vector<uint8_t> writeBuffer;
    uint8_t dataBuffer[10];
};

TEST_CASE_METHOD(HdlcppFixture, "hdlcpp", "[blocking]")
{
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
        readBuffer = bytes(frame7);
        CHECK(hdlcpp->read(dataBuffer).size == 0);
        // Check that the initial frame can still be decoded successfully
        readBuffer = bytes(frame1);
        CHECK(hdlcpp->read(dataBuffer).size == 2);
    }
}

TEST_CASE("hdlcpp write and read between two threads", "[blocking]")
{
    // Two instances connected back to back, each with a reader thread
    struct Pipe {
        Hdlcpp::Mutex mutex;
        std::vector<uint8_t> data;
    };
    Pipe aToB, bToA;
    const auto reader = [](Pipe& pipe) {
        return [&pipe](std::span<uint8_t> buffer) {
            for (;;) {
                {
                    std::lock_guard lock(pipe.mutex);
                    if (!pipe.data.empty()) {
                        const auto size { std::min(buffer.size(), pipe.data.size()) };
                        std::copy_n(pipe.data.begin(), size, buffer.begin());
                        pipe.data.erase(pipe.data.begin(), pipe.data.begin() + size);
                        return static_cast<int>(size);
                    }
                }
                Hdlcpp::sleepMilliseconds(1);
            }
        };
    };
    const auto writer = [](Pipe& pipe) {
        return [&pipe](std::span<const uint8_t> buffer) {
            std::lock_guard lock(pipe.mutex);
            pipe.data.insert(pipe.data.end(), buffer.begin(), buffer.end());
            return static_cast<int>(buffer.size());
        };
    };

    std::array<uint8_t, 16> readA {}, readB {};
    std::array<uint8_t, Hdlcpp::encodedSizeMax(16)> writeA {}, writeB {};
    Hdlcpp::Hdlcpp a { reader(bToA), writer(aToB), readA, writeA, 100, 1 };
    Hdlcpp::Hdlcpp b { reader(aToB), writer(bToA), readB, writeB, 100, 1 };

    std::thread aReader([&a] {
        std::array<uint8_t, 16> buffer {};
        a.read(buffer); // Only receives the ACKs, returns on the first data from b
    });

    std::vector<uint8_t> received;
    std::thread bReader([&b, &received] {
        std::array<uint8_t, 16> buffer {};
        for (int i = 0; i < 3; i++) {
            const auto response { b.read(buffer) };
            received.insert(received.end(), buffer.begin(), buffer.begin() + std::max(response.size, 0));
        }
    });

    for (uint8_t i = 1; i <= 3; i++)
        CHECK(a.write(0x01, { &i, 1 }) == 1);

    bReader.join();
    CHECK(received == std::vector<uint8_t> { 1, 2, 3 });

    const uint8_t done { 0xff };
    b.writeUnnumbered(0x01, { &done, 1 });
    aReader.join();
}
