#pragma once
#include "gs_renderer.hpp"

#include <cstdint>
#include <memory>
#include <vector>

// Quadro da GS lido de volta da GPU (RGBA8).
struct GSGLPresented
{
    std::vector<uint8_t> pixels;
    uint32_t width = 0;
    uint32_t height = 0;
    float aspectRatio = 0.0f;
};

// Dispositivo Vulkan do parallel-gs, na mesma GPU do contexto OpenGL da janela.
class GSGLInterop
{
public:
    GSGLInterop();
    ~GSGLInterop();
    Vulkan::Device &device();
    bool readback(const ParallelGS::ScanoutResult &scanout, GSGLPresented &out);

private:
    class Impl;
    std::unique_ptr<Impl> m_impl;
};
