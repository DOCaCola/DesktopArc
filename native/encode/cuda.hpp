// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "hardware.hpp"

// Only the driver ABI is needed. The CUDA toolkit is not installed with
// the application. CUDA_MEMCPY2D and device pointers use the 64-bit ABI.
namespace arc::encode::cuda {
using Address = uint64_t;
struct Copy2D {
    size_t source_x, source_y;
    unsigned source_type;
    const void *source_host;
    Address source_device;
    void *source_array;
    size_t source_pitch;
    size_t destination_x, destination_y;
    unsigned destination_type;
    void *destination_host;
    Address destination_device;
    void *destination_array;
    size_t destination_pitch;
    size_t width_bytes, height;
};
static_assert(sizeof(Copy2D) == 128);
inline void require(int status, const char *action) {
    if (status)
        throw std::runtime_error(std::string("CUDA ") + action + " failed with status " + std::to_string(status));
}

struct Api {
    Driver dll{L"nvcuda.dll"};
    int (WINAPI *device)(int *, IDXGIAdapter *) = dll.get<decltype(device)>("cuD3D11GetDevice");
    int (WINAPI *create)(void **, unsigned, int) = dll.get<decltype(create)>("cuCtxCreate_v2");
    int (WINAPI *destroy)(void *) = dll.get<decltype(destroy)>("cuCtxDestroy_v2");
    int (WINAPI *push)(void *) = dll.get<decltype(push)>("cuCtxPushCurrent_v2");
    int (WINAPI *pop)(void **) = dll.get<decltype(pop)>("cuCtxPopCurrent_v2");
    int (WINAPI *allocate)(Address *, size_t *, size_t, size_t, unsigned) = dll.get<decltype(allocate)>("cuMemAllocPitch_v2");
    int (WINAPI *free)(Address) = dll.get<decltype(free)>("cuMemFree_v2");
    int (WINAPI *copy)(const Copy2D *) = dll.get<decltype(copy)>("cuMemcpy2D_v2");
    int (WINAPI *attach)(void **, ID3D11Resource *, unsigned) = dll.get<decltype(attach)>("cuGraphicsD3D11RegisterResource");
    int (WINAPI *detach)(void *) = dll.get<decltype(detach)>("cuGraphicsUnregisterResource");
    int (WINAPI *map)(unsigned, void **, void *) = dll.get<decltype(map)>("cuGraphicsMapResources");
    int (WINAPI *unmap)(unsigned, void **, void *) = dll.get<decltype(unmap)>("cuGraphicsUnmapResources");
    int (WINAPI *array)(void **, void *, unsigned, unsigned) = dll.get<decltype(array)>("cuGraphicsSubResourceGetMappedArray");
    Api() { require(dll.get<int (WINAPI *)(unsigned)>("cuInit")(0), "initialization"); }
};
inline const Api &api() {
    static const Api driver;
    return driver;
}

class Context {
    const Api &driver = api();
    void *context = nullptr;
    void *texture = nullptr;
    Copy2D copy{};
  public:
    explicit Context(IDXGIAdapter &adapter) {
        int ordinal;
        require(driver.device(&ordinal, &adapter), "adapter selection");
        constexpr unsigned blocking_sync = 4;
        require(driver.create(&context, blocking_sync, ordinal), "context creation");
        void *previous;
        if (auto status = driver.pop(&previous)) {
            driver.destroy(context);
            require(status, "release current context");
        }
    }
    Context(const Context &) = delete;
    ~Context() {
        if (driver.push(context) == 0) {
            if (texture)
                driver.detach(texture);
            if (copy.destination_device)
                driver.free(copy.destination_device);
            pop();
        }
        driver.destroy(context);
    }
    void *handle() const { return context; }
    void *buffer() const { return reinterpret_cast<void *>(copy.destination_device); }
    uint32_t pitch() const { return uint32_t(copy.destination_pitch); }
    void bind(ID3D11Texture2D &picture, const Settings &settings) {
        require(driver.push(context), "context selection");
        OnExit release{[&] { pop(); }};
        copy.source_type = 3; // CU_MEMORYTYPE_ARRAY
        copy.destination_type = 2; // CU_MEMORYTYPE_DEVICE
        copy.width_bytes = settings.coded_width() * (settings.bit_depth == 10 ? 2 : 1);
        copy.height = settings.coded_height() * 3;
        require(driver.allocate(&copy.destination_device, &copy.destination_pitch, copy.width_bytes,
                                copy.height, 16), "allocate YUV planes");
        require(driver.attach(&texture, &picture, 0), "register D3D11 texture");
    }
    void transfer() {
        require(driver.push(context), "context selection");
        OnExit release{[&] { pop(); }};
        // Mapping waits for the shader. Unmapping returns ownership to D3D.
        require(driver.map(1, &texture, nullptr), "map D3D11 texture");
        int status = driver.array(&copy.source_array, texture, 0, 0);
        if (!status)
            status = driver.copy(&copy);
        require(driver.unmap(1, &texture, nullptr), "unmap D3D11 texture");
        require(status, "copy YUV planes");
    }
  private:
    void pop() const {
        void *previous;
        driver.pop(&previous);
    }
};
} // namespace arc::encode::cuda
