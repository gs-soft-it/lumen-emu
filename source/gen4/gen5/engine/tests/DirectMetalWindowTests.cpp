// SPDX-License-Identifier: GPL-2.0-only
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "MobileColorPassContract.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/sync.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/videoOut.h"
#include "loader/guestExecution.h"
#include "loader/timer.h"
#include "graphics/presentation/window/windowInternal.h"
#include "graphics/shader/shader.h"
#include "kernel/memory.h"

#include <cstdio>
#include <cstdlib>

namespace {
void Require(bool condition, const char* description) {
    if (!condition) {
        std::fprintf(stderr, "DIRECT_METAL_WINDOW_TEST FAIL %s: %s\n", description, SDL_GetError());
        std::abort();
    }
}

void CheckEventDelivery(Libs::Graphics::Presenter& presenter) {
    namespace Queue = Libs::LibKernel::EventQueue;
    namespace Video = Libs::VideoOut;
    auto& renderer = presenter.Renderer();
    Queue::KernelEqueue queue {};
    Require(Queue::KernelCreateEqueue(&queue, "graphics events") == 0 &&
            Libs::Graphics::Sync::AddEqEvent(renderer, queue, 0, nullptr) == 0,
            "register GPU interrupts");
    for (uint32_t data : {1u, 1u, 2u, 3u, 3u}) renderer.TriggerInterrupt(0, data);
    Queue::KernelEvent events[5] {};
    Libs::LibKernel::KernelUseconds timeout = 0;
    int count = 0;
    Require(Queue::KernelWaitEqueue(queue, events, 5, &count, &timeout) == 0 && count == 3 &&
            events[0].data == 1 && events[0].fflags == 2 && events[1].data == 2 &&
            events[1].fflags == 1 && events[2].data == 3 && events[2].fflags == 2,
            "preserve distinct interrupt payloads and count pending repeats");
    Require(Libs::Graphics::Sync::DeleteEqEvent(renderer, queue, 0) == 0, "remove GPU interrupt");
    Require(Loader::GuestExecution::InitializeRuntime(), "initialize the guest vblank clock");
    (void)Video::VideoOutInit(96, 64, presenter);
    const auto handle = Video::VideoOutOpen(255, 0, 0, nullptr);
    Require(handle > 0 && Video::VideoOutAddVblankEvent(queue, handle, nullptr) == 0,
            "register periodic vblanks");
    for (int i = 0; i < 3; ++i) Require(Video::VideoOutWaitVblank(handle) == 0, "wait for vblank");
    Require(Queue::KernelWaitEqueue(queue, events, 5, &count, &timeout) == 0 && count == 1 &&
            Video::VideoOutGetEventCount(&events[0]) >= 3 &&
            events[0].fflags == static_cast<uint32_t>(Video::VideoOutGetEventCount(&events[0])),
            "pending vblanks share one counter record");
    Require(Video::VideoOutClose(handle) == 0 && Queue::KernelDeleteEqueue(queue) == 0,
            "release video port and event queue");
    Video::VideoOutShutdown();
}

void CheckResizedDrawable(Libs::Graphics::WindowContext& window) {
    const auto device = window.graphic_ctx.device;
    vk::SwapchainCreateInfoKHR info {};
    info.surface = window.surface;
    info.minImageCount = 3;
    info.imageFormat = vk::Format::eB8G8R8A8Unorm;
    info.imageColorSpace = vk::ColorSpaceKHR::eSrgbNonlinear;
    info.imageExtent = {1280, 720};
    info.imageArrayLayers = 1;
    info.imageUsage = vk::ImageUsageFlagBits::eColorAttachment;
    info.preTransform = vk::SurfaceTransformFlagBitsKHR::eIdentity;
    info.compositeAlpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;
    info.presentMode = vk::PresentModeKHR::eFifo;
    vk::SwapchainKHR chain;
    Require(device.createSwapchainKHR(&info, nullptr, &chain) == vk::Result::eSuccess, "fixed 720p swapchain");
    Require(SDL_SetWindowSize(window.window, 160, 96) && SDL_SyncWindow(window.window), "resize Metal view");
    SDL_PumpEvents();
    Require(window.RefreshSurfaceCapabilities() &&
            window.surface_capabilities.capabilities.currentExtent != info.imageExtent,
            "layout changed the size of this layer's drawables");
    vk::Fence fence;
    const vk::FenceCreateInfo fence_info {};
    Require(device.createFence(&fence_info, nullptr, &fence) == vk::Result::eSuccess, "acquire fence");
    uint32_t index;
    const auto acquire = [&] { return device.acquireNextImageKHR(chain, 2'000'000'000, nullptr, fence, &index); };
    Require(acquire() == vk::Result::eErrorOutOfDateKHR, "reject resized drawable");
    device.destroySwapchainKHR(chain, nullptr);
    Require(device.createSwapchainKHR(&info, nullptr, &chain) == vk::Result::eSuccess, "restore 720p on same surface");
    Require(acquire() == vk::Result::eSuccess && device.resetFences(1, &fence) == vk::Result::eSuccess &&
            acquire() == vk::Result::eSuccess, "stable 720p acquisition after resize");
    device.destroySwapchainKHR(chain, nullptr);
    device.destroyFence(fence, nullptr);
}
}

int main() {
    // A stale external-driver preference must never redirect this build.
    ::setenv("SDL_VULKAN_LIBRARY", "/nonexistent/gen5-must-use-native-metal.dylib", 1);
    Common::InitializeThreads();
    Loader::Timer::Start();
    Common::Subsystems subsystems;
    subsystems.Initialize<Config::Lifecycle>();
    Config::ConfigOptions options;
    options.screen_width = 96;
    options.screen_height = 64;
    options.printf_direction = Config::LogDirection::Silent;
    options.shader_log_direction = Config::LogDirection::Silent;
    Config::Load(options);
    subsystems.Initialize<Log::Lifecycle>();
    subsystems.Initialize<Libs::LibKernel::Memory::Lifecycle>();
    Libs::Graphics::ShaderInit();
    Require(SDL_Init(SDL_INIT_VIDEO), "SDL video initialization");
    {
        Libs::Graphics::WindowContext window;
        window.graphic_ctx.screen_width = 96;
        window.graphic_ctx.screen_height = 64;
        const auto flags = window.InitialWindowFlags(false);
        Require((flags & SDL_WINDOW_METAL) != 0 && (flags & SDL_WINDOW_VULKAN) == 0,
                "native window flags");
        window.window = SDL_CreateWindow("Gen5 Metal verification", 96, 64, flags);
        Require(window.window != nullptr, "create window");
        window.CreateVulkan();
        Require(window.metal_view != nullptr && window.surface != nullptr &&
                window.graphic_ctx.device != nullptr && window.presenter != nullptr,
                "production Metal renderer initialization");
        auto& frame = window.presenter->PrepareBlankFrame(96, 64, true);
        const auto presented = Libs::Graphics::GetPresentedGuestFrameCount();
        window.presenter->Present(frame);
        Require(Libs::Graphics::GetPresentedGuestFrameCount() == presented + 1, "production frame presentation");
        Require(window.graphic_ctx.device.waitIdle() == vk::Result::eSuccess,
                "finish native presentation");
        Libs::Graphics::Tests::CheckReducedColorPass(window.presenter->Renderer(), Require);
        CheckEventDelivery(*window.presenter);
        window.presenter.reset();
        CheckResizedDrawable(window);
        for (unsigned iteration = 0; iteration < 3; ++iteration) {
            Require(window.RecreateSurface(), "recreate surface available");
            Require(window.RefreshSurfaceCapabilities(), "query recreated surface");
            Require(window.surface != nullptr && window.metal_view != nullptr &&
                    !window.surface_capabilities.formats.empty(), "recreate Metal surface");
        }
    }
    std::puts("DIRECT_METAL_WINDOW_TEST PASS production-init=1 present=1 recreate=3 destroy=1 external-loader=0");
}
