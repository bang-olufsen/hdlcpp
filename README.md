# hdlcpp
![Github Build](https://github.com/bang-olufsen/hdlcpp/workflows/build/badge.svg) [![codecov](https://codecov.io/gh/bang-olufsen/hdlcpp/branch/master/graph/badge.svg)](https://codecov.io/gh/bang-olufsen/hdlcpp) [![License](https://img.shields.io/badge/license-MIT_License-blue.svg?style=flat)](LICENSE)

Hdlcpp is a header-only C++20 framing protocol optimized for embedded communication. It uses the [HDLC](https://en.wikipedia.org/wiki/High-Level_Data_Link_Control) asynchronous framing format for handling data integrity and retransmissions. Hdlcpp is the successor of the [yahdlc](https://github.com/bang-olufsen/yahdlc) implementation written in C.

Coming from v1? See the [migration guide](MIGRATION.md).

* [Choosing between `Hdlcpp` and `Blocking`](#choosing-between-hdlcpp-and-blocking), then [`Hdlcpp`](#hdlcpp-non-blocking) or [`Blocking`](#blocking-read-and-write-for-threads)
* [Concepts](#concepts): write functions, addresses, stop-and-wait
* [Zephyr](#zephyr) and the [Python binding](#python-binding)
* [Protocol](#protocol): frame format, decoder, acknowledgement
* [Building and testing](#building-and-testing)

## Choosing between `Hdlcpp` and `Blocking`

Include `<hdlcpp/Hdlcpp.hpp>` for `Hdlcpp::Hdlcpp`, or `<hdlcpp/Blocking.hpp>` for `Hdlcpp::Blocking` too:

| | `Hdlcpp` | `Blocking` |
| --- | --- | --- |
| Blocks | No | Yes: `write()` until ACKed, `read()` until a frame |
| Retransmits | When you call `resend()` | Yes, in `write()` |
| Timeouts kept by | You | `write()` |
| Use it for | An event loop or work queue | Linux, or an RTOS with threads |

Both write frames through a chunk buffer you give them: a small one (e.g. 16 or 64 bytes) to save RAM, or `encodedSizeMax()` of the largest payload to write each frame in one call. Neither keeps the frame, so retransmitting needs the payload: `Blocking` has it until `write()` returns, an `Hdlcpp` user keeps it until it is ACKed.

Both use the same frames, so they can talk to each other: e.g. an MCU using `Hdlcpp` and a Linux host using `Blocking`.

```mermaid
flowchart LR
    blocking["Blocking"] --> hdlcpp["Hdlcpp"]
    hdlcpp --> core["Decoder, encode(),<br/>sequence numbers"]
```

The examples below use a UART: `uartWrite()` writes to it, and returns > 0 on success.

```cpp
int uartWrite(std::span<const uint8_t> data);
```

## `Hdlcpp`: non-blocking

`send()` writes an I-frame and returns: it is outstanding until `receive()` reports it `Acknowledged` or `Lost`. Lost means it was NACKed, or `timeout()` was called. Then `resend()` it with the same payload: it keeps its sequence number, so a peer that already got it takes it as a duplicate. After the `retries` in its `Config`, `resend()` returns `-ETIME`.

`receive()` takes the received bytes as they come, e.g. from a UART ISR ring buffer, and decodes them up to the end of the next frame. Call it until the bytes are used up.

```cpp
std::array<uint8_t, 256> readBuffer;  // Holds a received payload
std::array<uint8_t, 16> chunk;        // Encoding scratch
constexpr Hdlcpp::Config config { .addresses = Hdlcpp::addresses(0x01), .retries = 3 };
Hdlcpp::Hdlcpp<config> hdlcpp { readBuffer, chunk };

std::span<const uint8_t> sending;     // Owned by the queue until ACKed or given up

void send(std::span<const uint8_t> message)
{
    sending = message;
    if (hdlcpp.send(0x01, sending, uartWrite) > 0)
        startTimer();
    else
        sendNext(); // The transport failed: drop it, or retry later
}

void resendOrGiveUp()
{
    if (hdlcpp.resend(sending, uartWrite) > 0)
        startTimer();
    else
        sendNext(); // -ETIME: given up
}

void onReceived(std::span<const uint8_t> bytes)
{
    while (!bytes.empty()) {
        switch (hdlcpp.receive(bytes, uartWrite)) {
        case Hdlcpp::Event::Data:
            handle(hdlcpp.frame().payload);
            break;
        case Hdlcpp::Event::Acknowledged:
            stopTimer();
            sendNext();
            break;
        case Hdlcpp::Event::Lost: // NACKed
            stopTimer();
            resendOrGiveUp();
            break;
        default:
            break;
        }
    }
}

void onTimer()
{
    if (hdlcpp.timeout() == Hdlcpp::Event::Lost)
        resendOrGiveUp();
}
```

An ACKed frame, and a NACKed one that is resent:

```mermaid
sequenceDiagram
    App->>Hdlcpp: send()
    Hdlcpp->>Peer: DATA
    Peer->>Hdlcpp: ACK
    Hdlcpp-->>App: Acknowledged
```

```mermaid
sequenceDiagram
    App->>Hdlcpp: send()
    Hdlcpp->>Peer: DATA
    Peer->>Hdlcpp: NACK
    Hdlcpp-->>App: Lost
    App->>Hdlcpp: resend()
    Hdlcpp->>Peer: DATA (again)
    Peer->>Hdlcpp: ACK
    Hdlcpp-->>App: Acknowledged
```

Sending the next frame before the ACK gives up on the previous one. So an application that can cope with a lost frame (e.g. by asking again later) can skip the timer and `resend()`.

| `Event` | Meaning |
| --- | --- |
| `None` | Nothing for you: no frame ended yet, or e.g. an ACK of nothing outstanding |
| `Data` | A frame with data: `hdlcpp.frame().payload`, valid until the next `receive()` |
| `Duplicate` | A frame received twice: ACKed again, but no data |
| `Acknowledged` | The sent frame was ACKed |
| `Lost` | The sent frame was NACKed, or `timeout()`: `resend()` it, or give up |
| `Invalid` | A corrupted frame was dropped (an I-frame is NACKed) |
| `Overflow` | A frame with a payload larger than the read buffer was dropped |

## `Blocking`: read() and write() for threads

`Blocking` is opt in: `#include <hdlcpp/Blocking.hpp>`. It wraps an `Hdlcpp` around a transport read and write function. `write()` returns once the frame is ACKed, retransmitting on the way. `read()` returns the next payload, and handles the ACKs that `write()` waits for, so **keep `read()` running in a thread of its own**. Any number of threads can `write()`: they take turns.

```cpp
int uartRead(std::span<uint8_t> buffer); // May block

std::array<uint8_t, 256> readBuffer;
std::array<uint8_t, Hdlcpp::encodedSizeMax(256)> writeBuffer;
constexpr Hdlcpp::Config config { .addresses = Hdlcpp::addresses(0x01), .retries = 1 };
Hdlcpp::Blocking<config> hdlcpp { uartRead, uartWrite, readBuffer, writeBuffer };

void readerThread()
{
    std::array<uint8_t, 256> data;
    for (;;) {
        const auto [size, address] { hdlcpp.read(data) };
        if (size > 0)
            handle(std::span(data).first(size));
    }
}

void anyThread(std::span<const uint8_t> data)
{
    if (hdlcpp.write(0x01, data) < 0)
        error(); // -ETIME: not ACKed
}
```

The write timeout (100 ms) is the last constructor argument, and the retries after a timeout or NACK are the `retries` in the `Config`.

The write buffer is the chunk frames are written through. The size above writes each frame in one call; on an MCU with threads but little RAM, a small one does too, in several calls:

```cpp
std::array<uint8_t, 64> chunk;
Hdlcpp::Blocking<config> hdlcpp { uartRead, uartWrite, readBuffer, chunk };
```

```mermaid
flowchart LR
    writers["Writer threads"] -- "write()" --> blocking["Blocking"]
    blocking <-->|frames| uart[UART]
    blocking -- "read()" --> reader["Reader thread"]
```

The reader thread completes the writes:

```mermaid
sequenceDiagram
    participant Writer
    participant Reader
    participant Peer
    Writer->>Peer: write(): DATA
    Peer->>Reader: ACK
    Reader-->>Writer: ACKed
    Note over Writer: write() returns
```

| Call | Returns |
| --- | --- |
| `write(address, data)` | The size once ACKed, or `-ETIME` when not ACKed after the retries |
| `writeUnnumbered(address, data)` | The size once written: UI frames aren't ACKed |
| `read(buffer)` | `{ size, address }` of the next payload, 0 for a duplicate or when the transport read returned 0, or the transport's error |
| `close()` | Makes `read()` return once it has decoded the bytes of its current transport read: `-ENOMSG` if they ended no frame with a payload (e.g. an ACK, or only part of a frame), `-EIO` if a frame was invalid |

All calls return the transport's error, or `-EINVAL` for no data or an address that isn't listed, and `read()` returns `-EMSGSIZE` for a payload larger than its buffer. `Blocking` needs the transport function types `Hdlcpp::TransportRead` and `TransportWrite`, `Hdlcpp::Mutex` and `Hdlcpp::sleepMilliseconds()`. `hdlcpp/platform/Std.hpp` has them with `std::function`, and `hdlcpp/platform/Zephyr.hpp` with function pointers. Other platforms, or a project that wants e.g. `etl::delegate` or `mbed::Callback` for the transport, provide their own in `HdlcppPlatform.hpp`. Code that only includes `hdlcpp/Hdlcpp.hpp` needs none of them.

## Concepts

### Write functions

`Hdlcpp` does no I/O, takes no locks, doesn't allocate and doesn't block: use it from one context, e.g. a work queue. Everything it sends goes through the write function you pass, `int(std::span<const uint8_t>)` returning > 0 once all bytes are written. A short write truncates the frame: the receiver drops it, and only an I-frame is sent again.

### Addresses

The `Hdlcpp::Config` passed as the template argument lists the addresses frames are sent to and received from, and the `retries` of an I-frame. Every address is its own data link connection, in both directions, with its own sequence numbers (4 bytes each). Sending to an address that isn't listed returns `-EINVAL`, and frames from one are ignored (not ACKed), like frames for another station. Another `Config` is another type, so name your type once:

```cpp
constexpr Hdlcpp::Config pointToPoint { .addresses = Hdlcpp::addresses(0x01), .retries = 1 };
constexpr Hdlcpp::Config bus { .addresses = Hdlcpp::addressRange<0x10, 0x41>(), .retries = 1 };  // 50 addresses

using Device = Hdlcpp::Hdlcpp<pointToPoint>;
using BusController = Hdlcpp::Hdlcpp<bus>;
using Host = Hdlcpp::Blocking<pointToPoint>;
```

### Stop-and-wait

One frame waits for its ACK at a time. UI frames (`sendUnnumbered()`, `writeUnnumbered()`) are never ACKed, for links where the transport confirms delivery.

### encode() and Decoder

`Hdlcpp` is built from `encode()` and `Decoder`, which can be used on their own, e.g. to inspect captured traffic. `encode()` writes a frame into a buffer, through a chunk, or byte by byte. `Hdlcpp::encodedSizeMax(size)` is the largest encoded size of a payload, with every byte escaped.

## Zephyr

The repository is a Zephyr module (`zephyr/module.yml`). Add it to your `west.yml`:

```yaml
    - name: hdlcpp
      url: https://github.com/bang-olufsen/hdlcpp.git
      revision: <sha>
      path: modules/lib/hdlcpp
```

and enable it with `CONFIG_HDLCPP=y` (needs `CONFIG_CPP` and C++20). `#include <hdlcpp/Blocking.hpp>` adds `Blocking`, on a `k_mutex` and `k_msleep()`, with function pointers for the transport.

The module's Ztest suite runs with `west twister -T tests/zephyr -p native_sim` (add `-x ZEPHYR_EXTRA_MODULES=<hdlcpp>` when hdlcpp isn't in the west workspace).

## Python binding

A python binding of `Blocking`, made using [pybind11](https://github.com/pybind/pybind11), can be found under the [python](https://github.com/bang-olufsen/hdlcpp/tree/master/python) folder which can be used e.g. for automated testing.

## Protocol

The supported frames are DATA (I-frame with Poll bit), ACK (S-frame Receive Ready), NACK (S-frame Reject) and UI (unnumbered information, RFC 1662). All DATA frames are acknowledged or negative acknowledged; UI frames are not. The Address and Control fields use the 8-bit format, so the highest sequence number is 7. The FCS field is 16-bit.

### Frame

Flag | Address | Control | Payload | FCS | Flag
--- | --- | --- | --- | --- | ---
`0x7e` | 1 byte | 1 byte | 0..n bytes | 2 bytes | `0x7e`

Address, control, payload and FCS are escaped: `0x7e` and `0x7d` are sent as `0x7d` followed by the byte XOR `0x20`.

Control | Frame
--- | ---
`0b 0001 SSS0` | DATA (I-frame, N(S) `SSS`, Poll bit set)
`0b RRR0 0001` | ACK (S-frame Receive Ready, N(R) `RRR`)
`0b RRR0 1001` | NACK (S-frame Reject, N(R) `RRR`)
`0b 0000 0011` | UI (U-frame, unnumbered information)

### Decoder

The decoder is a state machine fed one byte at a time. It keeps no raw (escaped) data: it unescapes into the payload buffer and holds the last two bytes back as the FCS.

```mermaid
stateDiagram-v2
    direction LR
    [*] --> Hunt
    Hunt --> Address: flag
    Address --> Control: byte
    Control --> Data: byte
    Data --> Data: byte
    Data --> Address: flag (frame ends)
```

A flag ends a frame (Complete, Invalid or Overflow) and starts the next one. Back-to-back flags are skipped, and a flag right after the control byte ends a frame that is too short (Invalid). `0x7d` escapes the next byte, and `0x7d` followed by a flag aborts the frame (Invalid). `reset()` goes back to Hunt.

### Acknowledgement

DATA frames are acknowledged with the next sequence number (N(R) = N(S) + 1), and the sender only takes the ACK of its own frame: from the address it sent to, with that N(R).

```mermaid
sequenceDiagram
    A->>B: DATA N(S)=1
    B->>A: ACK N(R)=2
```

A corrupted DATA frame is NACKed, so the sender can resend it at once:

```mermaid
sequenceDiagram
    A-xB: DATA N(S)=1 (bad FCS)
    B->>A: NACK
    A->>B: DATA N(S)=1
```

A lost ACK makes the sender resend after its timeout. The receiver ACKs it again, but doesn't deliver it twice:

```mermaid
sequenceDiagram
    A->>B: DATA N(S)=1
    B-xA: ACK N(R)=2 (lost)
    A->>B: DATA N(S)=1 (duplicate)
    B->>A: ACK N(R)=2
```

A new frame can be taken as a duplicate too, see [Limitations](#limitations).

### Sequence numbers per address

Every address is its own data link connection with its own sequence numbers. The same N(S) on two addresses are two frames, and both are delivered:

```mermaid
sequenceDiagram
    A->>B: DATA address 0x01, N(S)=1
    A->>B: DATA address 0x02, N(S)=1
```

## Limitations

### No link reset

Sequence numbers are modulo 8, and hdlcpp has no link reset (SABM/UA in full HDLC) to bring both ends back in step. So a new DATA frame with the same N(S) as the last one received on its address is taken as a duplicate: it is ACKed, but not delivered, and the sender sees it as sent. That happens when:

* the sender restarts and its first frame has the receiver's last N(S) (1 in 8), or
* the sender gave up on 7 (or 15, ...) frames in a row that never arrived: with `Blocking`'s defaults, a peer that is unreachable for about 1.4 s while writes go on.

v1 behaves the same. Applications that must not lose data resynchronise both ends at a higher level after a restart or a failed write, e.g. with a handshake message.

## Building and testing

The build image `audiostreamingplatform/hdlcpp` (`scripts/Dockerfile`: Ubuntu 24.04 with everything below) is what CI runs in. `./build.sh -s` opens a shell in it, `./build.sh -h` lists the other commands, and `.devcontainer` uses it in VS Code. `scripts/build_buildenv.sh` builds and pushes the next version.

Or directly on Ubuntu 24.04, with `cmake`, `g++`, `libboost-dev` and `python3-dev`:

```sh
scripts/build_x86.sh   # Builds and installs hdlcpp and the tests
scripts/run_tests.sh   # Runs the unit tests
scripts/coverage.sh    # Line coverage, needs lcov
```

### Sanitizers and fuzzing

These run in the build image or on Ubuntu 24.04, and on CI for every pull request:

* `scripts/sanitizers.sh [address,undefined|thread]`: the unit tests with AddressSanitizer and UndefinedBehaviorSanitizer (default), or ThreadSanitizer.
* `scripts/fuzz.sh [seconds]`: builds `fuzz/FuzzHdlcpp.cpp` with clang and libFuzzer (`libclang-rt-18-dev`) and runs it (default 60 s). It fuzzes the `Decoder`, encode/decode round trips, and two `Hdlcpp` (a small and a full-size chunk) over lossy channels, resending lost frames, checking that data arrives intact, in order and at most once. Crashes are written to `.build-fuzz/artifacts`.

CI fuzzes for 1 minute. For a longer run, start the `fuzz` workflow by hand and give the seconds.
