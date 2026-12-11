// The screen of an iPhone or iPad (platform.h's device_screen_*) as a texture the viewport draws: each new frame is
// copied to the GPU before the studio draws. ImGui's texture IDs are SDL_GPUTexture pointers (imgui_impl_sdlgpu3).
#pragma once
#include <SDL3/SDL.h>
#include <vector>

struct DeviceScreen {
    SDL_GPUTexture *texture = nullptr;   // null until the first frame
    int width = 0;
    int height = 0;

    // Takes the newest frame, if one came, and uploads it.
    void update(SDL_GPUDevice *device);
    void release(SDL_GPUDevice *device);

private:
    SDL_GPUTransferBuffer *transfer = nullptr;
    Uint32 transfer_size = 0;
    std::vector<unsigned char> pixels;
};
