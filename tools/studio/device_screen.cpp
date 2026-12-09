#include "device_screen.h"
#include "platform.h"
#include <cstring>

// A texture of the frame's size, made again when the device turns (its frames change shape).
static SDL_GPUTexture *make_texture(SDL_GPUDevice *device, int width, int height) {
    SDL_GPUTextureCreateInfo info = {};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = (Uint32)width;
    info.height = (Uint32)height;
    info.layer_count_or_depth = 1;
    info.num_levels = 1;
    return SDL_CreateGPUTexture(device, &info);
}

void DeviceScreen::update(SDL_GPUDevice *device) {
    int frame_width = 0;
    int frame_height = 0;
    if (!device_screen_take_frame(pixels, frame_width, frame_height) || frame_width <= 0 || frame_height <= 0)
        return;
    if (!texture || frame_width != width || frame_height != height) {
        if (texture)
            SDL_ReleaseGPUTexture(device, texture);
        texture = make_texture(device, frame_width, frame_height);
        width = frame_width;
        height = frame_height;
    }
    Uint32 size = (Uint32)pixels.size();
    if (!transfer || size > transfer_size) {
        if (transfer)
            SDL_ReleaseGPUTransferBuffer(device, transfer);
        SDL_GPUTransferBufferCreateInfo info = {};
        info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        info.size = size;
        transfer = SDL_CreateGPUTransferBuffer(device, &info);
        transfer_size = size;
    }
    if (!texture || !transfer)
        return;
    void *mapped = SDL_MapGPUTransferBuffer(device, transfer, true);
    memcpy(mapped, pixels.data(), size);
    SDL_UnmapGPUTransferBuffer(device, transfer);

    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    SDL_GPUTextureTransferInfo source = {};
    source.transfer_buffer = transfer;
    SDL_GPUTextureRegion destination = {};
    destination.texture = texture;
    destination.w = (Uint32)width;
    destination.h = (Uint32)height;
    destination.d = 1;
    SDL_UploadToGPUTexture(copy, &source, &destination, true);
    SDL_EndGPUCopyPass(copy);
    SDL_SubmitGPUCommandBuffer(commands);
}

void DeviceScreen::release(SDL_GPUDevice *device) {
    if (texture)
        SDL_ReleaseGPUTexture(device, texture);
    if (transfer)
        SDL_ReleaseGPUTransferBuffer(device, transfer);
    texture = nullptr;
    transfer = nullptr;
    transfer_size = 0;
    height = 0;
    width = 0;
}
