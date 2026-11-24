// The VR build's SDL Vulkan entry points (tools/sdl_xr.py patches them into SDL_gpu_vulkan.c).
#pragma once

#include <SDL3/SDL_gpu.h>
#include <vulkan/vulkan.h>

extern "C" {
struct SM3DL_VulkanXRHooks {
    void *user;
    VkResult (*create_instance)(void *user, PFN_vkGetInstanceProcAddr gipa, const VkInstanceCreateInfo *info, VkInstance *out);
    VkPhysicalDevice (*physical_device)(void *user, VkInstance instance);
    VkResult (*create_device)(void *user, PFN_vkGetInstanceProcAddr gipa, VkPhysicalDevice physical,
                              const VkDeviceCreateInfo *info, VkDevice *out);
};
// SDL_CreateGPUDevice makes its instance and device through these while they're set
bool SM3DL_SetVulkanXRHooks(const SM3DL_VulkanXRHooks *hooks);
bool SM3DL_GetVulkanHandles(SDL_GPUDevice *device, VkInstance *instance, VkPhysicalDevice *physical, VkDevice *logical,
                            Uint32 *queue_family, Uint32 *queue_index);
// SDL's queue submit lock: OpenXR's xrBeginFrame, xrEndFrame, xrAcquireSwapchainImage and
// xrReleaseSwapchainImage may use the same VkQueue
void SM3DL_LockVulkanQueue(SDL_GPUDevice *device);
void SM3DL_UnlockVulkanQueue(SDL_GPUDevice *device);
// an SDL texture around an image SDL doesn't own (never allocated or destroyed by SDL)
SDL_GPUTexture *SM3DL_WrapVulkanImage(SDL_GPUDevice *device, const SDL_GPUTextureCreateInfo *info, VkImage image);
}
