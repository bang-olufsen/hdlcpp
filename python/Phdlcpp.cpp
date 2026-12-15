#include <hdlcpp/Blocking.hpp>
#include <pybind11/functional.h>
#include <pybind11/pybind11.h>
#include <memory>
#include <vector>

using Pybind11Read = std::function<char(int)>;
using Pybind11Write = std::function<int(pybind11::bytes)>;

namespace {

// Every address, as in v1
constexpr Hdlcpp::Config s_config { .addresses = Hdlcpp::addressRange<0x00, 0xff>(), .retries = 1 };

// Owns the buffers Hdlcpp::Blocking works on, so they live as long as the instance
struct Buffers {
    explicit Buffers(size_t bufferSize)
        : readBuffer(bufferSize)
        , writeBuffer(Hdlcpp::encodedSizeMax(bufferSize))
    {
    }

    std::vector<uint8_t> readBuffer;
    std::vector<uint8_t> writeBuffer;
};

class PythonHdlcpp : private Buffers, public Hdlcpp::Blocking<s_config> {
public:
    PythonHdlcpp(Pybind11Read read, Pybind11Write write, size_t bufferSize, uint16_t writeTimeout)
        : Buffers(bufferSize)
        , Hdlcpp::Blocking<s_config>(
              [read](std::span<uint8_t> buffer) {
                  // Read a single byte as the python serial read will wait for all bytes to be present
                  buffer[0] = static_cast<uint8_t>(read(1));
                  return 1;
              },
              [write](std::span<const uint8_t> buffer) {
                  // Called with the GIL released (read() and write() release it), and the bytes
                  // object is a Python object too
                  pybind11::gil_scoped_acquire gil;
                  return write(pybind11::bytes(reinterpret_cast<const char*>(buffer.data()), buffer.size()));
              },
              readBuffer, writeBuffer, writeTimeout)
    {
    }
};

} // namespace

PYBIND11_MODULE(phdlcpp, m)
{
    pybind11::class_<PythonHdlcpp>(m, "Hdlcpp")
        .def(pybind11::init<Pybind11Read, Pybind11Write, size_t, uint16_t>())
        .def(
            "read", [](PythonHdlcpp* hdlcpp, uint16_t length) {
                uint8_t data[length];

                auto response { hdlcpp->read({ data, length }) };
                return pybind11::bytes(reinterpret_cast<char*>(data), response.size >= 0 ? response.size : 0);
            },
            pybind11::call_guard<pybind11::gil_scoped_release>())
        .def("write", [](PythonHdlcpp* hdlcpp, char* data, uint16_t length) { return hdlcpp->write(Hdlcpp::AddressBroadcast, { reinterpret_cast<uint8_t*>(data), length }); }, pybind11::call_guard<pybind11::gil_scoped_release>())
        .def("close", [](PythonHdlcpp* hdlcpp) { hdlcpp->close(); }, pybind11::call_guard<pybind11::gil_scoped_release>());
}
