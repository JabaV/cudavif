#pragma once

#include <cuda_runtime.h>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <limits>

namespace archive_av1 {

inline void check(cudaError_t status, const char *operation) {
    if (status != cudaSuccess)
        throw std::runtime_error(std::string(operation) + ": " + cudaGetErrorString(status));
}
class Stream {
  public:
    Stream() { check(cudaStreamCreateWithFlags(&value, cudaStreamNonBlocking), "create stream"); }
    ~Stream() { cudaStreamDestroy(value); }
    Stream(const Stream &) = delete;
    operator cudaStream_t() const { return value; }

  private:
    cudaStream_t value{};
};
template <typename T> class DeviceBuffer {
  public:
    DeviceBuffer() = default;
    DeviceBuffer(const DeviceBuffer &) = delete;
    ~DeviceBuffer() {
        if (ptr)
            cudaFree(ptr);
    }
    void allocate(size_t n) {
        if (n > std::numeric_limits<size_t>::max() / sizeof(T))
            throw std::overflow_error("device buffer size");
        if (ptr)
            throw std::logic_error("device buffer already allocated");
        check(cudaMalloc(&ptr, n * sizeof(T)), "allocate device buffer");
        count = n;
    }
    void upload(const T *host, cudaStream_t stream) const {
        check(cudaMemcpyAsync(ptr, host, count * sizeof(T), cudaMemcpyHostToDevice, stream), "upload");
    }
    void download(T *host, cudaStream_t stream) const {
        check(cudaMemcpyAsync(host, ptr, count * sizeof(T), cudaMemcpyDeviceToHost, stream), "download");
    }
    T *ptr = nullptr;
    size_t count = 0;
};
} // namespace archive_av1
