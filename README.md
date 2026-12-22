# hdlcpp
![Github Build](https://github.com/bang-olufsen/hdlcpp/workflows/build/badge.svg) [![codecov](https://codecov.io/gh/bang-olufsen/hdlcpp/branch/master/graph/badge.svg)](https://codecov.io/gh/bang-olufsen/hdlcpp) [![License](https://img.shields.io/badge/license-MIT_License-blue.svg?style=flat)](LICENSE)

Hdlcpp is a header-only C++20 framing protocol optimized for embedded communication. It uses the [HDLC](https://en.wikipedia.org/wiki/High-Level_Data_Link_Control) asynchronous framing format for handling data integrity and retransmissions. Hdlcpp is the successor of the [yahdlc](https://github.com/bang-olufsen/yahdlc) implementation written in C.

* [Choosing a mode](#choosing-a-mode)
* [`Link<Mode::Chunked>`](#linkmodechunked-no-write-buffer): no write buffer, no retransmission
* [`Link<Mode::Buffered>`](#linkmodebuffered-retransmission-without-blocking): retransmission without blocking
* [`Blocking`](#blocking-read-and-write-for-threads): `read()` and `write()` for threads
* [Concepts](#concepts): receiving, write functions, addresses, stop-and-wait
* [Zephyr](#zephyr), [Python binding](#python-binding)
* [Protocol](#protocol): frame format, decoder, acknowledgement
* [Build and run unit tests](#build-and-run-unit-tests)

## Choosing a mode

Include `<hdlcpp/Hdlcpp.hpp>`, then pick one of three ways to use it:

| | `Link<Mode::Chunked>` | `Link<Mode::Buffered>` | `Blocking` |
| --- | --- | --- | --- |
| Blocks | No | No | Yes |
| Memory for sending | A small chunk | The largest encoded frame | The largest encoded frame |
| Retransmits | No | Yes | Yes |
| Timeouts kept by | You | You | `write()` |
| Use it for | An MCU short of RAM | An MCU event loop or work queue | Linux, or an RTOS with threads |

All three use the same frames, so they can talk to each other: e.g. an MCU using `Link<Mode::Chunked>` and a Linux host using `Blocking`.

```mermaid
flowchart LR
    chunked["Link#60;Mode::Chunked#62;"] --> core["Decoder, encode(),<br/>sequence numbers"]
    buffered["Link#60;Mode::Buffered#62;"] --> core
    blocking["Blocking"] --> buffered
```

The examples below use a UART: `uartWrite()` writes to it, and returns > 0 on success.

```cpp
int uartWrite(std::span<const uint8_t> data);
```

## `Link<Mode::Chunked>`: no write buffer

Frames are encoded through a small chunk buffer, and written chunk by chunk. The frame isn't kept, so **it can't be retransmitted**: when it is NACKed or not ACKed in time, it is `Lost`. Use it where RAM is short and the application can cope with a lost frame, e.g. by asking again.

```cpp
using Link = Hdlcpp::Link<Hdlcpp::Mode::Chunked>;

std::array<uint8_t, 256> payload;  // Holds a received payload
std::array<uint8_t, 16> chunk;     // Encoding scratch
Hdlcpp::Decoder decoder { payload };
Link link { chunk };

void send(std::span<const uint8_t> data)
{
    link.send(0x01, data, uartWrite);
}

void onReceived(std::span<const uint8_t> bytes)
{
    while (!bytes.empty()) {
        const auto [consumed, result] { decoder.push(bytes) };
        bytes = bytes.subspan(consumed);

        switch (link.receive(result, decoder.frame(), uartWrite)) {
        case Link::Event::Data:
            handle(decoder.frame().payload);
            break;
        case Link::Event::Lost:
            retry(); // The frame was NACKed
            break;
        default:
            break;
        }
    }
}
```

```mermaid
flowchart LR
    app[App] -- "send()" --> link["Link"]
    link -- "a chunk at a time" --> uart[UART]
    uart -- "bytes" --> decoder[Decoder]
    decoder -- "receive()" --> link
    link -- "Event" --> app
```

An ACKed frame, and a NACKed one:

```mermaid
sequenceDiagram
    App->>Link: send()
    Link->>Peer: DATA
    Peer->>Link: ACK
    Link-->>App: Acknowledged
```

```mermaid
sequenceDiagram
    App->>Link: send()
    Link->>Peer: DATA
    Peer->>Link: NACK
    Link-->>App: Lost
```

To also notice a missing ACK, start a timer after `send()` and call `link.timeout()` when it expires: it returns `Lost` if the frame is still outstanding. Sending the next frame before the ACK gives up on the previous one, so you can also just keep sending.

| `Event` | Meaning |
| --- | --- |
| `None` | Nothing for you (e.g. an invalid frame, which is NACKed) |
| `Data` | A frame with data: `decoder.frame().payload`, valid until the next `push()` |
| `Duplicate` | A frame received twice: ACKed again, but no data |
| `Acknowledged` | The sent frame was ACKed |
| `Lost` | The sent frame was NACKed, or `timeout()` |

## `Link<Mode::Buffered>`: retransmission without blocking

The frame is encoded into a write buffer and kept until it is ACKed. After a NACK, `receive()` sends it again; after a timeout, `timeout()` does. When the retries are used, it is `Failed`. Nothing blocks, so it fits an event loop or work queue: you keep the timer.

```cpp
using Link = Hdlcpp::Link<Hdlcpp::Mode::Buffered>;

std::array<uint8_t, 256> payload;                              // Holds a received payload
std::array<uint8_t, Hdlcpp::encodedSizeMax(256)> writeBuffer;  // Holds the sent frame
Hdlcpp::Decoder decoder { payload };
Link link { writeBuffer, 3 };                                  // 3 retries

void send(std::span<const uint8_t> data)
{
    // -EBUSY until the previous frame is ACKed or Failed
    if (link.send(0x01, data, uartWrite) > 0)
        startTimer();
}

void onReceived(std::span<const uint8_t> bytes)
{
    while (!bytes.empty()) {
        const auto [consumed, result] { decoder.push(bytes) };
        bytes = bytes.subspan(consumed);

        switch (link.receive(result, decoder.frame(), uartWrite)) {
        case Link::Event::Data:
            handle(decoder.frame().payload);
            break;
        case Link::Event::Acknowledged:
        case Link::Event::Failed:
            stopTimer(); // Done: the next frame can be sent
            break;
        default:
            break;
        }
    }
}

void onTimer()
{
    if (link.timeout(uartWrite) == Link::Event::Retransmitted)
        startTimer();
}
```

```mermaid
flowchart LR
    app[App] -- "send()" --> link["Link"]
    link -- "frame, kept" --> uart[UART]
    uart -- "bytes" --> decoder[Decoder]
    decoder -- "receive()" --> link
    timer[Timer] -- "timeout()" --> link
    link -- "Event" --> app
```

A NACKed frame is sent again, until the retries are used:

```mermaid
sequenceDiagram
    App->>Link: send()
    Link->>Peer: DATA
    Peer->>Link: NACK
    Link->>Peer: DATA (again)
    Peer->>Link: ACK
    Link-->>App: Acknowledged
```

```mermaid
sequenceDiagram
    App->>Link: send() (1 retry)
    Link-xPeer: DATA
    App->>Link: timeout()
    Link-xPeer: DATA (again)
    App->>Link: timeout()
    Link-->>App: Failed
```

| `Event` | Meaning |
| --- | --- |
| `None` | Nothing for you (e.g. an invalid frame, which is NACKed) |
| `Data` | A frame with data: `decoder.frame().payload`, valid until the next `push()` |
| `Duplicate` | A frame received twice: ACKed again, but no data |
| `Acknowledged` | The sent frame was ACKed |
| `Retransmitted` | The sent frame was NACKed or timed out, and sent again: restart the timer |
| `Failed` | The sent frame was NACKed or timed out after the retries |

## `Blocking`: read() and write() for threads

`Blocking` wraps a `Link<Mode::Buffered>` and a `Decoder` around a transport read and write function. `write()` returns once the frame is ACKed, retransmitting on the way. `read()` returns the next payload, and handles the ACKs that `write()` waits for, so **keep `read()` running in a thread of its own**. Any number of threads can `write()`: they take turns.

```cpp
int uartRead(std::span<uint8_t> buffer); // May block

std::array<uint8_t, 256> readBuffer;
std::array<uint8_t, Hdlcpp::encodedSizeMax(256)> writeBuffer;
Hdlcpp::Blocking<> hdlcpp { uartRead, uartWrite, readBuffer, writeBuffer };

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

The write timeout (100 ms) and retries (1) are the last constructor arguments.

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
| `read(buffer)` | `{ size, address }` of the next payload, 0 for a duplicate, or the transport's error |
| `close()` | Makes `read()` return after the next frame |

All calls return `-EINVAL` for no data, `-EMSGSIZE` for too much, or the transport's error. `Blocking` needs `Hdlcpp::Mutex` and `Hdlcpp::sleepMilliseconds()`: these are in `hdlcpp/platform/Std.hpp` and `hdlcpp/platform/Zephyr.hpp`, and other platforms can provide their own in `HdlcppConfig.hpp`. Set `HDLCPP_BLOCKING` to 0 to leave `Blocking` out.

## Concepts

### Receiving

`Decoder` is a state machine fed one byte, or a span, at a time (e.g. from a UART ISR ring buffer). Its buffer only has to hold the largest payload. When it ends a frame, pass it to `link.receive()`, which sends the ACK/NACK and returns an `Event`. Each mode has its own `Event`, with only what that mode can report.

### Write functions

A `Link` does no I/O, takes no locks, doesn't allocate and doesn't block: use it from one context, e.g. a work queue. Everything it sends goes through the write function you pass, `int(std::span<const uint8_t>)` returning > 0 on success.

### Addresses

Every address has its own sequence numbers. A link keeps them for `MaxAddresses` addresses (4 bytes each): a template argument, which defaults to `HDLCPP_MAX_ADDRESSES` (8, or `CONFIG_HDLCPP_MAX_ADDRESSES` on Zephyr). Set it when a link needs fewer or more. As a different count is a different type, name your type once:

```cpp
using HostLink = Hdlcpp::Link<Hdlcpp::Mode::Chunked, 1>;   // Point-to-point
using BusLink = Hdlcpp::Link<Hdlcpp::Mode::Buffered, 16>;
using Host = Hdlcpp::Blocking<1>;
```

### Stop-and-wait

One frame waits for its ACK at a time. UI frames (`sendUnnumbered()`, `writeUnnumbered()`) are never ACKed, for links where the transport confirms delivery.

### encode() and Decoder

The links are built from `encode()` and `Decoder`, which can be used on their own, e.g. to inspect captured traffic. `encode()` writes a frame into a buffer, through a chunk, or byte by byte. `Hdlcpp::encodedSizeMax(size)` is the largest encoded size of a payload, with every byte escaped.

## Zephyr

The repository is a Zephyr module (`zephyr/module.yml`). Add it to your `west.yml`:

```yaml
    - name: hdlcpp
      url: https://github.com/bang-olufsen/hdlcpp.git
      revision: <sha>
      path: modules/lib/hdlcpp
```

and enable it with `CONFIG_HDLCPP=y` (needs `CONFIG_CPP` and C++20). Both link modes are always available. Options:

* `CONFIG_HDLCPP_MAX_ADDRESSES`: the default `MaxAddresses` (8).
* `CONFIG_HDLCPP_BLOCKING`: `Hdlcpp::Blocking`, on a `k_mutex` and `k_msleep()` (off by default).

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

### Sequence numbers per address

Every address is its own data link connection with its own sequence numbers, as the Linux FEP driver numbers them. The same N(S) on two addresses are two frames, and both are delivered:

```mermaid
sequenceDiagram
    Host->>FEP: DATA address 0x01, N(S)=0
    Host->>FEP: DATA address 0x02, N(S)=0
```

## Build and run unit tests

The build setup is configured to be run from the given Docker Container. Tested with a PC running 64 bit Ubuntu. WSL will also work.

* [Clone](https://docs.github.com/en/get-started/getting-started-with-git/about-remote-repositories) this repository.
* Install Docker: `sudo apt install docker.io`. For WSL follow [this guide](https://docs.microsoft.com/en-us/windows/wsl/tutorials/wsl-containers).
* Run `./build.sh -h` to see build options.

NOTE: If using remote-containers for ie. VSCode you can open the folder in the container automatically (see `.devcontainer`).

### Sanitizers and fuzzing

These run on Ubuntu 24.04, and on CI for every pull request:

* `scripts/sanitizers.sh [address,undefined|thread]`: the unit tests with AddressSanitizer and UndefinedBehaviorSanitizer (default), or ThreadSanitizer.
* `scripts/fuzz.sh [seconds]`: builds `fuzz/FuzzHdlcpp.cpp` with clang and libFuzzer (`libclang-rt-18-dev`) and runs it (default 60 s). It fuzzes the `Decoder`, encode/decode round trips, and a `Link<Mode::Chunked>` and `Link<Mode::Buffered>` over lossy channels, checking that data arrives intact, in order and at most once. Crashes are written to `.build-fuzz/artifacts`.

CI fuzzes for 1 minute. For a longer run, start the `fuzz` workflow by hand and give the seconds.
