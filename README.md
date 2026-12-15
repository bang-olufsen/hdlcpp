# hdlcpp
![Github Build](https://github.com/bang-olufsen/hdlcpp/workflows/build/badge.svg) [![codecov](https://codecov.io/gh/bang-olufsen/hdlcpp/branch/master/graph/badge.svg)](https://codecov.io/gh/bang-olufsen/hdlcpp) [![License](https://img.shields.io/badge/license-MIT_License-blue.svg?style=flat)](LICENSE)

Hdlcpp is a header-only C++20 framing protocol optimized for embedded communication. It uses the [HDLC](https://en.wikipedia.org/wiki/High-Level_Data_Link_Control) asynchronous framing format for handling data integrity and retransmissions. Hdlcpp is the successor of the [yahdlc](https://github.com/bang-olufsen/yahdlc) implementation written in C.

## Usage

Hdlcpp has two layers:

* The core: `encode()`, `Decoder` and `Link`. It does no I/O, takes no locks, doesn't allocate or block, and works on buffers the caller owns. Use it from one context, e.g. an RTOS work queue.
* `Hdlcpp::Hdlcpp`: a blocking `read()`/`write()` on top of the core, for a reader thread and writer threads (e.g. on Linux).

Include `<hdlcpp/Hdlcpp.hpp>` only. It includes the parts the configuration needs from `hdlcpp/core/`, `hdlcpp/blocking/` and `hdlcpp/platform/`.

```mermaid
flowchart LR
    rx[Transport RX] -- bytes --> decoder[Decoder]
    decoder -- "DecodeResult, Frame" --> link[Link]
    link -- "Event::Data" --> app[Application]
    link -- "ACK / NACK" --> tx[Transport TX]
    app -- payload --> link
    link -- "encodeInformation()" --> tx
    subgraph blocking ["Hdlcpp: blocking read / write"]
        decoder
        link
    end
```

### Core

`Decoder` is a state machine fed one byte (or a span) at a time, e.g. from a UART ISR ring buffer. It unescapes into its buffer, which only has to hold the largest payload. `Link` keeps the sequence numbers, sends the ACKs/NACKs through the given write function and tells which frames to deliver.

```cpp
std::array<uint8_t, MaxPayload> frameBuffer;
std::array<uint8_t, Hdlcpp::encodedSizeMax(MaxPayload)> writeBuffer;
Hdlcpp::Decoder decoder { frameBuffer };
Hdlcpp::Link link;

void onReceived(std::span<const uint8_t> data)
{
    while (!data.empty()) {
        const auto [consumed, result] { decoder.push(data) };
        data = data.subspan(consumed);

        const auto& frame { decoder.frame() };
        switch (link.receive(result, frame, uartWrite)) {
        case Hdlcpp::Link::Event::Data:
            handle(frame.address, frame.payload); // Valid until the next push()
            break;
        case Hdlcpp::Link::Event::Rejected:
            // Retransmit the outstanding frame (still in writeBuffer)
            break;
        case Hdlcpp::Link::Event::Lost:
            // NACK of a streamed frame: it can't be retransmitted
            break;
        default:
            break;
        }
    }
}

void send(Hdlcpp::Address address, std::span<const uint8_t> data)
{
    const auto size { link.encodeInformation(address, data, writeBuffer) };
    if (size > 0)
        uartWrite(std::span(writeBuffer).first(size));
}
```

`encode()` also takes a `void(uint8_t)` callable, to encode straight into a FIFO, or a small chunk buffer and a write function.

#### Without a write buffer: no retransmission

`streamInformation()` and `streamUnnumbered()` encode through a small chunk buffer (e.g. 64 bytes on the stack) instead of a buffer for the whole frame. The encoded frame isn't kept, so **a streamed I-frame can't be retransmitted**: its NACK is reported as `Event::Lost` (not `Rejected`), and a missing ACK is never reported. Use it where memory is short and the peer copes with a lost frame, e.g. an MCU talking to its host.

```cpp
std::array<uint8_t, 64> chunk;
link.streamInformation(address, payload, chunk, uartWrite);
```

### Blocking

```cpp
hdlcpp = std::make_shared<Hdlcpp::Hdlcpp>(
    [this](std::span<uint8_t> buffer) { return serial->read(buffer); },
    [this](std::span<const uint8_t> buffer) { return serial->write(buffer); },
    readBuffer, writeBuffer, writeTimeout, writeRetries);
```

`readBuffer` holds the largest payload, `writeBuffer` `Hdlcpp::encodedSizeMax()` of it. `read()` must run in a thread of its own, as it receives the ACKs `write()` waits for. The platform hooks it needs (`Hdlcpp::Mutex`, `Hdlcpp::sleepMilliseconds()`) are in `hdlcpp/platform/Std.hpp` and `hdlcpp/platform/Zephyr.hpp`, picked by `hdlcpp/platform/Platform.hpp`. Other platforms can provide their own in `HdlcppConfig.hpp`.

## Zephyr

The repository is a Zephyr module (`zephyr/module.yml`). Add it to your `west.yml`:

```yaml
    - name: hdlcpp
      url: https://github.com/bang-olufsen/hdlcpp.git
      revision: <sha>
      path: modules/lib/hdlcpp
```

and enable it with `CONFIG_HDLCPP=y` (needs `CONFIG_CPP` and C++20). Options:

* `CONFIG_HDLCPP_MAX_ADDRESSES`: the addresses `Link` keeps sequence numbers for (default 8).
* `CONFIG_HDLCPP_BLOCKING`: the blocking `Hdlcpp::Hdlcpp` wrapper, on a `k_mutex` and `k_msleep()` (default off: use the core from a work queue).

The module's Ztest suite runs with `west twister -T tests/zephyr -p native_sim` (add `-x ZEPHYR_EXTRA_MODULES=<hdlcpp>` when hdlcpp isn't in the west workspace).

## Python binding

A python binding made using [pybind11](https://github.com/pybind/pybind11) can be found under the [python](https://github.com/bang-olufsen/hdlcpp/tree/master/python) folder which can be used e.g. for automated testing.

## HDLC implementation

The supported frames are DATA (I-frame with Poll bit), ACK (S-frame Receive Ready), NACK (S-frame Reject) and UI (unnumbered information, RFC 1662). All DATA frames are acknowledged or negative acknowledged; UI frames are not, for links where the transport confirms delivery. The Address and Control fields use the 8-bit format, so the highest sequence number is 7. The FCS field is 16-bit.

Sequence numbers are kept per address: every address is its own data link connection (as in the Linux FEP driver). A DATA frame with the same sequence number as the last one from its address is a retransmission: it is ACKed again but not delivered. An ACK only completes a write when it comes from the address written to, with the next sequence number. `Link` tracks a fixed number of addresses: 8 by default, set `HDLCPP_MAX_ADDRESSES` to change it.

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
