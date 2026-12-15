# hdlcpp
![Github Build](https://github.com/bang-olufsen/hdlcpp/workflows/build/badge.svg) [![codecov](https://codecov.io/gh/bang-olufsen/hdlcpp/branch/master/graph/badge.svg)](https://codecov.io/gh/bang-olufsen/hdlcpp) [![License](https://img.shields.io/badge/license-MIT_License-blue.svg?style=flat)](LICENSE)

Hdlcpp is a header-only C++20 framing protocol optimized for embedded communication. It uses the [HDLC](https://en.wikipedia.org/wiki/High-Level_Data_Link_Control) asynchronous framing format for handling data integrity and retransmissions. Hdlcpp is the successor of the [yahdlc](https://github.com/bang-olufsen/yahdlc) implementation written in C.

## Usage

Hdlcpp has two layers:

* The core: `encode()`, `Decoder` and `Link`. It does no I/O, takes no locks, doesn't allocate or block, and works on buffers the caller owns. Use it from one context, e.g. an RTOS work queue.
* `Hdlcpp::Hdlcpp`: a blocking `read()`/`write()` on top of the core, for a reader thread and writer threads (e.g. on Linux).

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

`encode()` also takes a `void(uint8_t)` callable, to encode straight into a FIFO without a write buffer.

### Blocking

```cpp
hdlcpp = std::make_shared<Hdlcpp::Hdlcpp>(
    [this](std::span<uint8_t> buffer) { return serial->read(buffer); },
    [this](std::span<const uint8_t> buffer) { return serial->write(buffer); },
    readBuffer, writeBuffer, writeTimeout, writeRetries);
```

`readBuffer` holds the largest payload, `writeBuffer` `Hdlcpp::encodedSizeMax()` of it. `read()` must run in a thread of its own, as it receives the ACKs `write()` waits for. Platforms without `std::mutex` or `std::this_thread` can provide `HdlcppConfig.hpp` with `Hdlcpp::Mutex` and `Hdlcpp::sleepMilliseconds()`.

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

Acknowledge of frame | Negative acknowledge of frame | Acknowledge of frame lost
--- | --- | ---
![](https://bang-olufsen.gravizo.com/svg?%3B%0A%40startuml%3B%0Ahide%20footbox%3B%0AA%20-%3E%20B:%20DATA%20[sequence%20number%20=%201]%3B%0AB%20-%3E%20A:%20DATA%20[sequence%20number%20=%204]%3B%0AB%20-%3E%20A:%20ACK%20[sequence%20number%20=%202]%3B%0AA%20-%3E%20B:%20ACK%20[sequence%20number%20=%205]%3B%0A%40enduml) | ![](https://bang-olufsen.gravizo.com/svg?%3B%0A%40startuml%3B%0Ahide%20footbox%3B%0AA%20-%3E%20B:%20DATA%20[sequence%20number%20=%201]%3B%0AB%20-%3E%20A:%20NACK%20[sequence%20number%20=%201]%3B%0AA%20-%3E%20B:%20DATA%20[sequence%20number%20=%201]%3B%0A%40enduml) | ![](https://bang-olufsen.gravizo.com/svg?%3B%0A%40startuml%3B%0Ahide%20footbox%3B%0AA%20-%3E%20B:%20DATA%20[sequence%20number%20=%201]%3B%0AB%20-%3Ex%20A:%20ACK%20[sequence%20number%20=%202]%3B%0A...%20Timeout%20...%3B%0AA%20-%3E%20B:%20DATA%20[sequence%20number%20=%201]%3B%0A%40enduml)

## Build and run unit tests

The build setup is configured to be run from the given Docker Container. Tested with a PC running 64 bit Ubuntu. WSL will also work.

* [Clone](https://docs.github.com/en/get-started/getting-started-with-git/about-remote-repositories) this repository.
* Install Docker: `sudo apt install docker.io`. For WSL follow [this guide](https://docs.microsoft.com/en-us/windows/wsl/tutorials/wsl-containers).
* Run `./build.sh -h` to see build options.

NOTE: If using remote-containers for ie. VSCode you can open the folder in the container automatically (see `.devcontainer`).
