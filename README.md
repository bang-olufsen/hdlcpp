# hdlcpp
![Github Build](https://github.com/bang-olufsen/hdlcpp/workflows/build/badge.svg) [![codecov](https://codecov.io/gh/bang-olufsen/hdlcpp/branch/master/graph/badge.svg)](https://codecov.io/gh/bang-olufsen/hdlcpp) [![License](https://img.shields.io/badge/license-MIT_License-blue.svg?style=flat)](LICENSE)

Hdlcpp is a header-only C++20 framing protocol optimized for embedded communication. It uses the [HDLC](https://en.wikipedia.org/wiki/High-Level_Data_Link_Control) asynchronous framing format for handling data integrity and retransmissions. Hdlcpp is the successor of the [yahdlc](https://github.com/bang-olufsen/yahdlc) implementation written in C.

## Usage

Include `<hdlcpp/Hdlcpp.hpp>` only. It includes the parts the configuration needs from `hdlcpp/core/`, `hdlcpp/blocking/` and `hdlcpp/platform/`.

There are three ways to use hdlcpp. Pick the one that fits the memory and threading of your system:

| | `Link<Mode::Chunked>` | `Link<Mode::Buffered>` | `Blocking` |
| --- | --- | --- | --- |
| Blocks | No | No | Yes: `write()` waits for the ACK |
| Write buffer | No: a small chunk (e.g. 16 bytes) | Yes: the largest encoded frame | Yes: the largest encoded frame |
| Retransmission | No: an unacknowledged frame is `Lost` | Yes: after a NACK or `timeout()` | Yes: after a NACK or the write timeout |
| Timeouts | Kept by the caller | Kept by the caller | Kept by `write()` |
| Threads and locks | None: use it from one context | None: use it from one context | A reader thread, writer threads and a mutex |
| Typical use | An MCU short of RAM, talking to its host | An MCU work queue or event loop | Linux, or an RTOS with threads to spare |

All three share the same frame format, decoder and sequence number handling, so they all talk to each other: e.g. an MCU using `Link<Mode::Chunked>` to a Linux host using `Blocking`.

```mermaid
flowchart TB
    subgraph core ["Shared by all three"]
        frame["Frame, encode()"]
        decoder["Decoder"]
        state["Sequence numbers per address,<br/>ACK/NACK, duplicates"]
    end
    chunked["Link#60;Mode::Chunked#62;<br/>no write buffer"] --> core
    buffered["Link#60;Mode::Buffered#62;<br/>write buffer, retransmission"] --> core
    blocking["Blocking<br/>read() / write() for threads"] --> buffered
```

### Common to all three

**Receiving.** `Decoder` is a state machine fed one byte, or a span, at a time (e.g. from a UART ISR ring buffer). It unescapes into a buffer you give it, which only has to hold the largest payload. When it ends a frame, `Link::receive()` sends its ACK/NACK through your write function and tells you what the frame was, as an `Event`. Each mode has its own `Event`, holding only what that mode can report.

**Writing.** A `Link` does no I/O itself. Every function that sends something takes a write function, `int(std::span<const uint8_t>)` returning > 0 on success: e.g. a lambda calling your UART driver.

**Addresses.** Every address is its own data link connection with its own sequence numbers. A link keeps them for a fixed number of addresses, the `MaxAddresses` template argument (4 bytes each). It defaults to `HDLCPP_MAX_ADDRESSES` (8, or `CONFIG_HDLCPP_MAX_ADDRESSES` on Zephyr), so most code never spells it out. Set it per instance when a link needs fewer or more, e.g. 1 for a point-to-point UART. A different count is a different type, so name the type you use once:

```cpp
// e.g. in HostLink.hpp
using HostLink = Hdlcpp::Link<Hdlcpp::Mode::Chunked, 1>;
using BusLink = Hdlcpp::Link<Hdlcpp::Mode::Buffered, 16>;
```

**Stop-and-wait.** One I-frame is outstanding at a time: the next one is sent after the ACK. UI frames (`sendUnnumbered()`, `writeUnnumbered()`) are never acknowledged, for links where the transport confirms delivery.

### `Link<Mode::Chunked>`: no write buffer, no retransmission

Frames are encoded through a small chunk buffer: your write function is called each time it is full, and with the rest at the end. The encoded frame isn't kept, so **an I-frame that isn't acknowledged can't be retransmitted**: a NACK or a `timeout()` reports it `Lost`, and it is up to the application (or the peer) to cope, e.g. by asking again. Use it where RAM is short and frames are larger than you want to buffer twice.

```mermaid
flowchart LR
    app[Application] -- "send(address, payload, write)" --> link["Link#60;Chunked#62;"]
    link -- "encode()" --> chunk["chunk<br/>(e.g. 16 bytes)"]
    chunk -- "write() each time it is full" --> tx[Transport TX]
    rx[Transport RX] -- bytes --> decoder[Decoder]
    decoder -- "DecodeResult, Frame" --> link
    link -- "ACK / NACK" --> tx
    link -- "Event" --> app
```

An I-frame is ACKed, or lost on a NACK or timeout:

```mermaid
sequenceDiagram
    participant App
    participant Link as Link#60;Chunked#62;
    participant Peer
    App->>Link: send(payload)
    Link->>Peer: DATA N(S)=1 (chunk by chunk)
    Peer->>Link: ACK N(R)=2
    Link-->>App: Event::Acknowledged
    App->>Link: send(payload)
    Link->>Peer: DATA N(S)=2 (chunk by chunk)
    Peer->>Link: NACK
    Link-->>App: Event::Lost (not kept, so not resent)
    App->>Link: send(payload)
    Link-xPeer: DATA N(S)=3 (lost)
    Note over App: no ACK in time
    App->>Link: timeout()
    Link-->>App: Event::Lost
```

`receive()` returns a `Link<Mode::Chunked>::Event`:

| Event | Meaning |
| --- | --- |
| `None` | Nothing for you: an invalid frame (NACKed if it was an I-frame), or an ACK/NACK of nothing outstanding |
| `Data` | An I-frame (ACKed) or UI frame: `decoder.frame().payload`, valid until the next `push()` |
| `Duplicate` | A retransmitted I-frame already received: ACKed again, but no data |
| `Acknowledged` | The outstanding I-frame was ACKed |
| `Lost` | The outstanding I-frame was NACKed (`receive()`) or not ACKed in time (`timeout()`) |

Sending the next I-frame before the outstanding one is ACKed gives up on it: a late ACK of it is ignored. So when you don't care whether frames arrive, you can just keep sending and never call `timeout()`.

```cpp
#include <hdlcpp/Hdlcpp.hpp>

using HostLink = Hdlcpp::Link<Hdlcpp::Mode::Chunked, 1>;

constexpr size_t MaxPayload { 256 };
constexpr Hdlcpp::Address HostAddress { 0x01 };

std::array<uint8_t, MaxPayload> frameBuffer; // Decoded payload
std::array<uint8_t, 16> chunk;               // Encoding scratch: no write buffer
Hdlcpp::Decoder decoder { frameBuffer };
HostLink link { chunk };

int uartWrite(std::span<const uint8_t> data); // Your transport, returns > 0 on success

// From the UART RX work item, with what the ISR put in the ring buffer
void onReceived(std::span<const uint8_t> data)
{
    while (!data.empty()) {
        const auto [consumed, result] { decoder.push(data) };
        data = data.subspan(consumed);

        const auto& frame { decoder.frame() };
        switch (link.receive(result, frame, uartWrite)) {
        case HostLink::Event::Data:
            handle(frame.address, frame.payload); // Valid until the next push()
            break;
        case HostLink::Event::Acknowledged:
            stopTimer();
            break;
        case HostLink::Event::Lost:
            stopTimer();
            reportLost(); // The frame can't be sent again: e.g. resend the request
            break;
        default:
            break;
        }
    }
}

void send(std::span<const uint8_t> payload)
{
    if (link.send(HostAddress, payload, uartWrite) > 0)
        startTimer(); // Optional: calls onTimer() when no ACK came in time
}

void onTimer()
{
    if (link.timeout() == HostLink::Event::Lost)
        reportLost();
}
```

### `Link<Mode::Buffered>`: retransmission without blocking

The link encodes an I-frame into a write buffer and keeps it there until it is ACKed. After a NACK, `receive()` writes it again itself; after a timeout, `timeout()` does. Once the given number of retries is used, the frame is `Failed`. Nothing blocks: the link fits an event loop or a work queue, and you keep the timer. While an I-frame is outstanding, `send()` and `sendUnnumbered()` return `-EBUSY`, as the write buffer holds it.

```mermaid
flowchart LR
    app[Application] -- "send(address, payload, write)" --> link["Link#60;Buffered#62;"]
    link -- "encode()" --> buffer["write buffer<br/>(kept until ACKed)"]
    buffer -- "write(), again after a NACK or timeout()" --> tx[Transport TX]
    rx[Transport RX] -- bytes --> decoder[Decoder]
    decoder -- "DecodeResult, Frame" --> link
    link -- "ACK / NACK" --> tx
    link -- "Event" --> app
    timer[Your timer] -- "timeout(write)" --> link
```

A NACKed or timed out I-frame is retransmitted, until the retries are used:

```mermaid
sequenceDiagram
    participant App
    participant Link as Link#60;Buffered#62; (retries = 2)
    participant Peer
    App->>Link: send(payload)
    Link->>Peer: DATA N(S)=1
    Peer->>Link: NACK
    Link->>Peer: DATA N(S)=1 (from the write buffer)
    Link-->>App: Event::Retransmitted
    Peer-xLink: ACK N(R)=2 (lost)
    Note over App: no ACK in time
    App->>Link: timeout(write)
    Link->>Peer: DATA N(S)=1
    Link-->>App: Event::Retransmitted
    Note over Peer: duplicate: ACKed, not delivered twice
    Peer->>Link: ACK N(R)=2
    Link-->>App: Event::Acknowledged
```

```mermaid
sequenceDiagram
    participant App
    participant Link as Link#60;Buffered#62; (retries = 1)
    participant Peer
    App->>Link: send(payload)
    Link-xPeer: DATA N(S)=1 (lost)
    App->>Link: timeout(write)
    Link-xPeer: DATA N(S)=1 (lost)
    Link-->>App: Event::Retransmitted
    App->>Link: timeout(write)
    Link-->>App: Event::Failed (given up)
```

`receive()` and `timeout()` return a `Link<Mode::Buffered>::Event`:

| Event | Meaning |
| --- | --- |
| `None` | Nothing for you: an invalid frame (NACKed if it was an I-frame), an ACK/NACK of nothing outstanding, or `timeout()` with nothing outstanding |
| `Data` | An I-frame (ACKed) or UI frame: `decoder.frame().payload`, valid until the next `push()` |
| `Duplicate` | A retransmitted I-frame already received: ACKed again, but no data |
| `Acknowledged` | The outstanding I-frame was ACKed: the next can be sent |
| `Retransmitted` | The outstanding I-frame was NACKed or timed out, and written again: restart the timer |
| `Failed` | The outstanding I-frame was NACKed or timed out after the retries (or its retransmission couldn't be written): given up |

```cpp
#include <hdlcpp/Hdlcpp.hpp>

using DeviceLink = Hdlcpp::Link<Hdlcpp::Mode::Buffered>;

constexpr size_t MaxPayload { 64 };
constexpr Hdlcpp::Address DeviceAddress { 0x02 };
constexpr uint8_t Retries { 3 };

std::array<uint8_t, MaxPayload> frameBuffer;                              // Decoded payload
std::array<uint8_t, Hdlcpp::encodedSizeMax(MaxPayload)> writeBuffer;      // The outstanding frame
Hdlcpp::Decoder decoder { frameBuffer };
DeviceLink link { writeBuffer, Retries };

int uartWrite(std::span<const uint8_t> data); // Your transport, returns > 0 on success

void onEvent(DeviceLink::Event event)
{
    switch (event) {
    case DeviceLink::Event::Acknowledged:
        stopTimer();
        sendNextQueued(); // The write buffer is free again
        break;
    case DeviceLink::Event::Retransmitted:
        startTimer();
        break;
    case DeviceLink::Event::Failed:
        stopTimer();
        reportFailed();
        sendNextQueued();
        break;
    default:
        break;
    }
}

// From the UART RX work item
void onReceived(std::span<const uint8_t> data)
{
    while (!data.empty()) {
        const auto [consumed, result] { decoder.push(data) };
        data = data.subspan(consumed);

        const auto& frame { decoder.frame() };
        const auto event { link.receive(result, frame, uartWrite) };
        if (event == DeviceLink::Event::Data)
            handle(frame.address, frame.payload); // Valid until the next push()
        else
            onEvent(event);
    }
}

// From the timer work item
void onTimer()
{
    onEvent(link.timeout(uartWrite));
}

int send(std::span<const uint8_t> payload)
{
    const auto result { link.send(DeviceAddress, payload, uartWrite) };
    if (result > 0)
        startTimer();
    return result; // -EBUSY while the previous frame is outstanding: queue it
}
```

### `Blocking`: read() and write() for threads

`Hdlcpp::Blocking` wraps a `Link<Mode::Buffered>` and a `Decoder` around a transport read and write function. `write()` sends an I-frame and blocks until it is ACKed, retransmitting after a NACK or the write timeout. `read()` blocks until a frame with data arrives, and on the way handles the ACKs/NACKs the writers wait for. So **`read()` must run continuously in a thread of its own**. Any number of threads can call `write()`: they take turns, one I-frame at a time. A single mutex guards the link and transport writes, and is never held while waiting.

```mermaid
flowchart LR
    subgraph writers ["Writer threads"]
        w1["write()"]
        w2["writeUnnumbered()"]
    end
    subgraph blocking ["Blocking"]
        link["Link#60;Buffered#62;"]
        decoder[Decoder]
        mutex(("mutex"))
    end
    reader["Reader thread:<br/>read() in a loop"]
    w1 -- "send(), then wait for the ACK<br/>(retransmit on timeout)" --> link
    w2 -- "sendUnnumbered()" --> link
    link -- "TransportWrite" --> tx[Transport TX]
    rx[Transport RX] -- "TransportRead (may block)" --> decoder
    decoder --> link
    link -- "ACK / NACK / retransmit" --> tx
    link -- "Acknowledged / Failed" --> w1
    reader --> decoder
    decoder -- "payload, address" --> reader
```

How a write completes:

```mermaid
sequenceDiagram
    participant Writer as Writer thread
    participant Reader as Reader thread
    participant Peer
    Writer->>Peer: write(): DATA N(S)=1
    Note over Writer: waits up to writeTimeout ms
    Peer->>Reader: NACK
    Reader->>Peer: DATA N(S)=1 (retransmitted by read())
    Peer->>Reader: ACK N(R)=2
    Reader-->>Writer: Acknowledged
    Note over Writer: write() returns the size
    Peer->>Reader: DATA N(S)=5
    Reader->>Peer: ACK N(R)=6
    Note over Reader: read() returns the payload and address
```

| Call | Returns |
| --- | --- |
| `write(address, data)` | The size written once ACKed, `-ETIME` when not ACKed after the retries, `-EMSGSIZE` when it doesn't fit the write buffer, `-EINVAL` for no data, or the transport's error |
| `writeUnnumbered(address, data)` | The size written (UI frames aren't ACKed), or an error as for `write()` |
| `read(buffer)` | `ReadResponse { size, address }`: the payload size, 0 for a duplicate or end of stream, or an error from the transport. After `close()` it returns after the next frame, also with `-EIO`, `-ENOMSG` or `-EMSGSIZE` |

```cpp
#include <hdlcpp/Hdlcpp.hpp>

constexpr size_t MaxPayload { 256 };
constexpr uint16_t WriteTimeout { 100 }; // ms to wait for an ACK, 0 to not wait
constexpr uint8_t WriteRetries { 3 };

void run(Serial& serial)
{
    std::array<uint8_t, MaxPayload> readBuffer;
    std::array<uint8_t, Hdlcpp::encodedSizeMax(MaxPayload)> writeBuffer;

    Hdlcpp::Blocking<> hdlcpp {
        [&serial](std::span<uint8_t> buffer) { return serial.read(buffer.data(), buffer.size()); },
        [&serial](std::span<const uint8_t> buffer) { return serial.write(buffer.data(), buffer.size()); },
        readBuffer, writeBuffer, WriteTimeout, WriteRetries,
    };

    std::thread reader([&hdlcpp] {
        std::array<uint8_t, MaxPayload> data;
        for (;;) {
            const auto [size, address] { hdlcpp.read(data) };
            if (size > 0)
                handle(address, std::span(data).first(size));
            else if (size < 0)
                break; // Transport error
        }
    });

    // From any thread
    if (hdlcpp.write(0x01, payload) == -ETIME)
        std::cerr << "Not acknowledged\n";

    // ...
    reader.join();
}
```

The platform hooks `Blocking` needs (`Hdlcpp::Mutex`, `Hdlcpp::sleepMilliseconds()`) are in `hdlcpp/platform/Std.hpp` and `hdlcpp/platform/Zephyr.hpp`, picked by `hdlcpp/platform/Platform.hpp`. Other platforms can provide their own in `HdlcppConfig.hpp`. Set `HDLCPP_BLOCKING` to 0 to leave `Blocking` out, and with it `std::function` and the platform hooks.

### Lower level: encode() and Decoder

The links are built from `encode()` and `Decoder`, which are usable on their own, e.g. to inspect captured traffic or build another link. `encode(frame, buffer)` encodes into a buffer, `encode(frame, chunk, write)` through a chunk, and `encode(frame, output)` byte by byte into a `void(uint8_t)` callable such as a FIFO. `Hdlcpp::encodedSizeMax(payloadSize)` is the worst case (every byte escaped) encoded size.

## Zephyr

The repository is a Zephyr module (`zephyr/module.yml`). Add it to your `west.yml`:

```yaml
    - name: hdlcpp
      url: https://github.com/bang-olufsen/hdlcpp.git
      revision: <sha>
      path: modules/lib/hdlcpp
```

and enable it with `CONFIG_HDLCPP=y` (needs `CONFIG_CPP` and C++20). Both link modes are always available. Options:

* `CONFIG_HDLCPP_MAX_ADDRESSES`: the default `MaxAddresses` of `Link` and `Blocking` (default 8).
* `CONFIG_HDLCPP_BLOCKING`: `Hdlcpp::Blocking`, on a `k_mutex` and `k_msleep()` (default off: use a `Link` from a work queue).

The module's Ztest suite runs with `west twister -T tests/zephyr -p native_sim` (add `-x ZEPHYR_EXTRA_MODULES=<hdlcpp>` when hdlcpp isn't in the west workspace).

## Python binding

A python binding of `Blocking`, made using [pybind11](https://github.com/pybind/pybind11), can be found under the [python](https://github.com/bang-olufsen/hdlcpp/tree/master/python) folder which can be used e.g. for automated testing.

## HDLC implementation

The supported frames are DATA (I-frame with Poll bit), ACK (S-frame Receive Ready), NACK (S-frame Reject) and UI (unnumbered information, RFC 1662). All DATA frames are acknowledged or negative acknowledged; UI frames are not, for links where the transport confirms delivery. The Address and Control fields use the 8-bit format, so the highest sequence number is 7. The FCS field is 16-bit.

Sequence numbers are kept per address: every address is its own data link connection (as in the Linux FEP driver). A DATA frame with the same sequence number as the last one from its address is a retransmission: it is ACKed again but not delivered. An ACK only completes a write when it comes from the address written to, with the next sequence number. A link tracks a fixed number of addresses: its `MaxAddresses` template argument, `HDLCPP_MAX_ADDRESSES` (8) by default.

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
    [*] --> Hunt
    Hunt --> Address: flag
    Address --> Address: flag (empty frame, skipped)
    Address --> Control: byte
    Control --> Data: byte
    Data --> Data: byte (payload, FCS held back)
    Data --> Address: flag / Complete, Invalid or Overflow
    Control --> Address: flag / Invalid (too short)
    Address --> Hunt: reset()
    Control --> Hunt: reset()
    Data --> Hunt: reset()
```

`0x7d` sets an escape flag for the next byte; `0x7d` followed by a flag aborts the frame (Invalid).

### Acknowledgement

DATA frames are acknowledged with the next sequence number (N(R) = N(S) + 1), and the writer only takes the ACK of its own frame: from the address written to, with that N(R).

```mermaid
sequenceDiagram
    participant A
    participant B
    A->>B: DATA N(S)=1
    B->>A: ACK N(R)=2
    Note over A: write() returns
```

A corrupted DATA frame is NACKed, and resent at once:

```mermaid
sequenceDiagram
    participant A
    participant B
    A-xB: DATA N(S)=1 (bad FCS)
    B->>A: NACK
    A->>B: DATA N(S)=1
    B->>A: ACK N(R)=2
```

A lost ACK makes the writer resend after its timeout. The receiver ACKs the retransmission again, but doesn't deliver it twice:

```mermaid
sequenceDiagram
    participant A
    participant B
    A->>B: DATA N(S)=1
    Note over B: delivered
    B-xA: ACK N(R)=2 (lost)
    Note over A: timeout
    A->>B: DATA N(S)=1
    Note over B: duplicate, not delivered
    B->>A: ACK N(R)=2
```

UI frames are neither acknowledged nor checked for duplicates:

```mermaid
sequenceDiagram
    participant A
    participant B
    A->>B: UI
    Note over B: delivered
```

### Sequence numbers per address

Every address is its own data link connection with its own sequence numbers, as the Linux FEP driver numbers them. The same N(S) on two addresses are two frames:

```mermaid
sequenceDiagram
    participant Host
    participant FEP
    Host->>FEP: DATA address 0x01, N(S)=0
    FEP->>Host: ACK address 0x01, N(R)=1
    Host->>FEP: DATA address 0x02, N(S)=0
    Note over FEP: delivered: not a duplicate of 0x01
    FEP->>Host: ACK address 0x02, N(R)=1
```

## Build and run unit tests

The build setup is configured to be run from the given Docker Container. Tested with a PC running 64 bit Ubuntu. WSL will also work.

* [Clone](https://docs.github.com/en/get-started/getting-started-with-git/about-remote-repositories) this repository.
* Install Docker: `sudo apt install docker.io`. For WSL follow [this guide](https://docs.microsoft.com/en-us/windows/wsl/tutorials/wsl-containers).
* Run `./build.sh -h` to see build options.

NOTE: If using remote-containers for ie. VSCode you can open the folder in the container automatically (see `.devcontainer`).
