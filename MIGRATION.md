# Migrating from hdlcpp v1 to v2

The frames on the wire are the same, so a v2 peer works with a v1 peer and both ends can move separately, with two exceptions that need both ends on v2:

* **UI frames:** v1 doesn't know them, and takes a UI frame (`writeUnnumbered()`) as an ACK.
* **More than one address:** v1 keeps one sequence number for all addresses, so it can drop a frame from v2 as a duplicate when two addresses use the same N(S).

In v2, `Blocking` takes the place of the v1 `Hdlcpp` class, with the same constructor arguments except `writeRetries`, `read()`, `write()` and `close()`. Its template argument is an `Hdlcpp::Config` that lists the addresses you use and the retries, see [Addresses](README.md#addresses). `Hdlcpp::addressRange<0x00, 0xff>()` lists them all, as v1 accepted any:

```cpp
// v1
#include <Hdlcpp.hpp>
Hdlcpp::StaticBuffer<256> readBuffer;
Hdlcpp::StaticBuffer<Hdlcpp::Calculate<256>::WithOverhead> writeBuffer;
Hdlcpp::Hdlcpp hdlcpp { uartRead, uartWrite, readBuffer, writeBuffer, writeTimeout, writeRetries };

// v2
#include <hdlcpp/Blocking.hpp>
std::array<uint8_t, 256> readBuffer;
std::array<uint8_t, Hdlcpp::encodedSizeMax(256)> writeBuffer;
constexpr Hdlcpp::Config config { .addresses = Hdlcpp::addresses(0x01), .retries = writeRetries };
Hdlcpp::Blocking<config> hdlcpp { uartRead, uartWrite, readBuffer, writeBuffer, writeTimeout };
```

| v1 | v2 |
| --- | --- |
| `#include <Hdlcpp.hpp>` | `#include <hdlcpp/Blocking.hpp>` (`hdlcpp/Hdlcpp.hpp` for the non-blocking `Hdlcpp` only) |
| `Hdlcpp::Hdlcpp` | `Hdlcpp::Blocking<config>`. In v2, `Hdlcpp::Hdlcpp` is the non-blocking class: a v1 `Hdlcpp::Hdlcpp` that you don't rename doesn't compile. |
| `writeRetries` constructor argument | `retries` in the `Config` |
| `Hdlcpp::TransportAddress` | `Hdlcpp::Address` |
| `Hdlcpp::Calculate<N>::WithOverhead` | `Hdlcpp::encodedSizeMax(N)`. The v1 size was 2 bytes short when every byte needs escaping. |
| `Hdlcpp::StaticBuffer<N>` | `std::array<uint8_t, N>`, or any buffer that converts to `std::span` |
| `Hdlcpp::Container`, `ConstContainer` | `std::span<uint8_t>`, `std::span<const uint8_t>` |
| `Hdlcpp::AddressBroadcast`, `ReadResponse` | Unchanged |
| `TransportRead`, `TransportWrite` | Unchanged with the standard library; function pointers on Zephyr (see Platform below) |

## Short on RAM? Use a smaller write buffer

v1 needed a write buffer for the largest encoded frame: 522 bytes for a 256 byte payload. In v2 the write buffer is only the chunk frames are written through, so it can be much smaller. Only the buffer changes:

```cpp
std::array<uint8_t, 64> writeBuffer;
Hdlcpp::Blocking<config> hdlcpp { uartRead, uartWrite, readBuffer, writeBuffer, writeTimeout };
```

`write()` still retransmits: the payload you pass stays valid until it returns, so it encodes it again. A frame then takes several transport writes instead of one.

## Things to check

* **Mocks:** `read()`, `write()` and `close()` are no longer `virtual`. Mock the transport functions you pass to the constructor, or wrap `Blocking` in a class of your own.
* **Sequence numbers are per address:** v1 kept one counter for all addresses, and could drop a frame as a duplicate when two addresses used the same N(S). v2 keeps them per listed address, see [Addresses](README.md#addresses).
* **ACKs must match:** a v1 `write()` took any ACK as its own. In v2, the ACK must have the address and N(R) of the frame that was sent.
* **`read()` after `close()`:** it returns once it has decoded the bytes of its current transport read, as in v1. It returns `-ENOMSG` when they ended no frame with a payload for it, e.g. an ACK or only part of a frame.
* **Sequence numbers:** still modulo 8 with no link reset, as in v1: after a restart or 7 frames given up in a row, a new frame can be taken as a duplicate. See [Limitations](README.md#limitations).
* **Platform:** `Blocking` needs `Hdlcpp::TransportRead`/`TransportWrite`, `Hdlcpp::Mutex` and `Hdlcpp::sleepMilliseconds()`. The standard library versions (`std::function`) and Zephyr versions (function pointers) are included. Other platforms provide them in `HdlcppPlatform.hpp`, e.g. with `etl::delegate`, or use the non-blocking `Hdlcpp` and include only `hdlcpp/Hdlcpp.hpp`.
* **New in v2:** `writeUnnumbered()` sends UI frames, and payloads larger than the write buffer are fine. On an MCU without threads, the non-blocking [`Hdlcpp`](README.md#hdlcpp-non-blocking) replaces the blocking API.
* **Python binding:** unchanged, except that `writeRetries` is gone: it retries once.
