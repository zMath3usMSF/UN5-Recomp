#include "gs_gl_interop.h"
#include "context.hpp"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <array>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#ifdef _WIN32
#include <windows.h>
#define GL_CALL __stdcall
#else
#include <unistd.h>
#define GL_CALL
#endif

namespace
{
    constexpr unsigned Texture2D = 0x0DE1, ShaderRead = 0x9591, General = 0x958D;
    constexpr auto MemoryHandle = Vulkan::ExternalHandle::get_opaque_memory_handle_type();
    constexpr auto SemaphoreHandle = Vulkan::ExternalHandle::get_opaque_semaphore_handle_type();
    constexpr VkImageUsageFlags ImageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

    [[noreturn]] void fail(const std::string &message)
    {
        throw std::runtime_error("parallel-gs interop: " + message);
    }
    template <typename T>
    T load(const char *name)
    {
        auto proc = glfwGetProcAddress(name);
        if (!proc)
            fail(std::string("missing OpenGL entry point ") + name);
        return reinterpret_cast<T>(proc);
    }

    struct GL
    {
#define GL_FN(ret, name, args)              \
    using name##Proc = ret(GL_CALL *) args; \
    name##Proc name = load<name##Proc>("gl" #name)
        GL_FN(void, GetIntegerv, (unsigned, int *));
        GL_FN(void, GetUnsignedBytei_vEXT, (unsigned, unsigned, unsigned char *));
        GL_FN(unsigned, GetError, ());
        GL_FN(void, CreateMemoryObjectsEXT, (int, unsigned *));
        GL_FN(void, DeleteMemoryObjectsEXT, (int, const unsigned *));
        GL_FN(void, MemoryObjectParameterivEXT, (unsigned, unsigned, const int *));
        GL_FN(void, GenTextures, (int, unsigned *));
        GL_FN(void, DeleteTextures, (int, const unsigned *));
        GL_FN(void, BindTexture, (unsigned, unsigned));
        GL_FN(void, TexParameteri, (unsigned, unsigned, int));
        GL_FN(void, TexStorageMem2DEXT, (unsigned, int, unsigned, int, int, unsigned, uint64_t));
        GL_FN(void, GenSemaphoresEXT, (int, unsigned *));
        GL_FN(void, DeleteSemaphoresEXT, (int, const unsigned *));
        GL_FN(void, WaitSemaphoreEXT, (unsigned, unsigned, const unsigned *, unsigned, const unsigned *, const unsigned *));
        GL_FN(void, SignalSemaphoreEXT, (unsigned, unsigned, const unsigned *, unsigned, const unsigned *, const unsigned *));
        GL_FN(void, Flush, ());
        GL_FN(void, Finish, ());
#ifdef _WIN32
        GL_FN(void, ImportMemoryWin32HandleEXT, (unsigned, uint64_t, unsigned, void *));
        GL_FN(void, ImportSemaphoreWin32HandleEXT, (unsigned, unsigned, void *));
#else
        GL_FN(void, ImportMemoryFdEXT, (unsigned, uint64_t, unsigned, int));
        GL_FN(void, ImportSemaphoreFdEXT, (unsigned, unsigned, int));
#endif
#undef GL_FN
        // Erros pendentes de outro codigo GL (raylib) nao sao do interop.
        void clearErrors()
        {
            for (int i = 0; i < 16 && GetError(); ++i)
            {
            }
        }
        void check(const char *operation)
        {
            auto error = GetError();
            if (error)
                fail(std::string(operation) + " (GL error " + std::to_string(error) + ")");
        }
        void import(unsigned object, Vulkan::ExternalHandle handle, uint64_t size = 0)
        {
            if (!handle)
                fail("could not export Vulkan handle");
#ifdef _WIN32
            if (size)
                ImportMemoryWin32HandleEXT(object, size, 0x9587, handle.handle);
            else
                ImportSemaphoreWin32HandleEXT(object, 0x9587, handle.handle);
            CloseHandle(handle.handle); // Win32 imports retain their own reference.
#else
            if (size)
                ImportMemoryFdEXT(object, size, 0x9586, handle.handle);
            else
                ImportSemaphoreFdEXT(object, 0x9586, handle.handle);
            // A successful fd import transfers ownership to OpenGL.
            auto error = GetError();
            if (error)
            {
                close(handle.handle);
                fail("fd import failed (GL error " + std::to_string(error) + ")");
            }
#endif
            check("external object import");
        }
    };

    struct DeviceState
    {
        GL gl;
        Vulkan::Context context;
        Vulkan::Device device;
        DeviceState()
        {
            if (!Vulkan::Context::init_loader(nullptr))
                fail("Vulkan loader unavailable");

            context.set_num_thread_indices(1);
            if (!context.init_instance(nullptr, 0))
                fail("Vulkan instance initialization failed");

            int uuidCount = 0;
            gl.GetIntegerv(0x9596, &uuidCount); // GL_NUM_DEVICE_UUIDS_EXT
            std::vector<std::array<unsigned char, VK_UUID_SIZE>> uuids(uuidCount);

            for (int i = 0; i < uuidCount; ++i)
                gl.GetUnsignedBytei_vEXT(0x9597, i, uuids[i].data());

            gl.check("device UUID query");
            uint32_t count = 0;
            vkEnumeratePhysicalDevices(context.get_instance(), &count, nullptr);
            std::vector<VkPhysicalDevice> devices(count);
            vkEnumeratePhysicalDevices(context.get_instance(), &count, devices.data());
            VkPhysicalDevice selected = VK_NULL_HANDLE;

            for (auto gpu : devices)
            {
                VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
                VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
                vkGetPhysicalDeviceProperties2(gpu, &props);
                for (const auto &uuid : uuids)
                    if (memcmp(uuid.data(), id.deviceUUID, VK_UUID_SIZE) == 0)
                        selected = gpu;
            }

            if (!selected)
                fail("no Vulkan device matches the OpenGL device UUID");

            VkPhysicalDeviceExternalImageFormatInfo external{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
            external.handleType = MemoryHandle;

            VkPhysicalDeviceImageFormatInfo2 format{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &external};
            format.format = VK_FORMAT_R8G8B8A8_UNORM;
            format.type = VK_IMAGE_TYPE_2D;
            format.tiling = VK_IMAGE_TILING_OPTIMAL;
            format.usage = ImageUsage;
            VkExternalImageFormatProperties externalProps{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 props{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &externalProps};
            if (vkGetPhysicalDeviceImageFormatProperties2(selected, &format, &props) != VK_SUCCESS ||
                !(externalProps.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))
                fail("RGBA8 external image memory is not exportable");
            VkPhysicalDeviceExternalSemaphoreInfo semInfo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO};
            semInfo.handleType = SemaphoreHandle;
            VkExternalSemaphoreProperties semProps{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
            vkGetPhysicalDeviceExternalSemaphoreProperties(selected, &semInfo, &semProps);
            if (!(semProps.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT))
                fail("binary external semaphores are not exportable");

            // Granite enables the platform external-object extensions when available.
            if (!context.init_device(selected, VK_NULL_HANDLE, nullptr, 0))
                fail("Vulkan device initialization failed");

            device.set_context(context);
            device.init_frame_contexts(2);
            device.next_frame_context();
        }
    };

}

class GSGLInterop::Impl
{
public:
    std::shared_ptr<DeviceState> state;
    Vulkan::BufferHandle readbackBuffer;

    Impl()
    {
        if (!glfwGetCurrentContext())
            fail("a current OpenGL context is required");
        state = std::make_shared<DeviceState>();
    }

    ~Impl()
    {
        state->device.wait_idle();
    }
};

GSGLInterop::GSGLInterop() : m_impl(std::make_unique<Impl>())
{
}
GSGLInterop::~GSGLInterop() = default;

Vulkan::Device &GSGLInterop::device()
{
    return m_impl->state->device;
}

// O quadro volta para a CPU (~1,3 MB em 640x512) e sobe por glTexSubImage como no backend de CPU.
// O caminho sem copia (GL_EXT_memory_object/semaphore) do branch original da GL_INVALID_OPERATION
// no driver da NVIDIA no Windows depois da inicializacao.
bool GSGLInterop::readback(const ParallelGS::ScanoutResult &scanout, GSGLPresented &out)
{
    if (!scanout.image)
        return false;
    if (scanout.image->get_format() != VK_FORMAT_R8G8B8A8_UNORM)
        fail("unexpected scanout format");

    auto &d = device();
    const unsigned width = scanout.image->get_width(), height = scanout.image->get_height();
    const VkDeviceSize bytes = VkDeviceSize(width) * height * 4u;
    auto &impl = *m_impl;
    if (!impl.readbackBuffer || impl.readbackBuffer->get_create_info().size < bytes)
    {
        Vulkan::BufferCreateInfo info{};
        info.domain = Vulkan::BufferDomain::CachedHost;
        info.size = bytes;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        impl.readbackBuffer = d.create_buffer(info);
        if (!impl.readbackBuffer)
            fail("readback buffer allocation failed");
    }

    auto cmd = d.request_command_buffer();
    cmd->copy_image_to_buffer(*impl.readbackBuffer, *scanout.image, 0, {0, 0, 0}, {width, height, 1}, 0, 0,
                              {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1});
    cmd->barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    Vulkan::Fence fence;
    d.submit(cmd, &fence);
    fence->wait();

    const auto *mapped = static_cast<const uint8_t *>(d.map_host_buffer(*impl.readbackBuffer, Vulkan::MEMORY_ACCESS_READ_BIT));
    out.pixels.assign(mapped, mapped + bytes);
    d.unmap_host_buffer(*impl.readbackBuffer, Vulkan::MEMORY_ACCESS_READ_BIT);
    out.width = width;
    out.height = height;
    out.aspectRatio = 4.0f / 3.0f;
    if (scanout.mode_width && scanout.mode_height && scanout.internal_height)
        out.aspectRatio *= (float(scanout.internal_width) / scanout.mode_width) /
                           (float(scanout.internal_height) / scanout.mode_height);
    return true;
}
