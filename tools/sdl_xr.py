"""A copy of SDL 3.4.0 with a small Vulkan patch for the VR build (src/sm3dl_sdl_xr.h).

SDL_GPU has no OpenXR entry point, and XR_KHR_vulkan_enable2 wants the runtime to create the
Vulkan instance and device. The patch adds, in SDL_gpu_vulkan.c only:
  - hooks for creating the instance, picking the physical device and creating the device
    (xrCreateVulkanInstanceKHR, xrGetVulkanGraphicsDevice2KHR, xrCreateVulkanDeviceKHR),
    used only by SDL_CreateGPUDevice while they're set, never by the driver probe;
  - the instance, physical device, device and queue family SDL ended up with;
  - SDL's queue submit lock, for the OpenXR calls that may use the same queue;
  - a texture made around an existing VkImage (an OpenXR swapchain image), which SDL never
    allocates or destroys;
  - no memory defragmenting: SDL moves textures to new memory inside one thread's submit while
    other threads still record into the old ones, which lost the game's texture uploads
    (SM3DL_SDL_DEFRAG=1 turns it back on).
With no hooks set and none of the new functions called, SDL behaves as before apart from the
defragmenting. The flat build uses this copy too.

    python3 tools/sdl_xr.py <SDL source dir> <patched copy>
"""
import hashlib
import pathlib
import shutil
import sys

C = 'src/gpu/vulkan/SDL_gpu_vulkan.c'

PREAMBLE = r'''
// ---- sm3dl: OpenXR hooks (tools/sdl_xr.py) ----
typedef struct SM3DL_VulkanXRHooks {
    void *user;
    VkResult (*create_instance)(void *user, PFN_vkGetInstanceProcAddr gipa, const VkInstanceCreateInfo *info, VkInstance *out);
    VkPhysicalDevice (*physical_device)(void *user, VkInstance instance);
    VkResult (*create_device)(void *user, PFN_vkGetInstanceProcAddr gipa, VkPhysicalDevice physical, const VkDeviceCreateInfo *info, VkDevice *out);
} SM3DL_VulkanXRHooks;
static SM3DL_VulkanXRHooks sm3dl_xr_hooks;
static bool sm3dl_xr_hooked = false;   // set by SM3DL_SetVulkanXRHooks
static bool sm3dl_xr_creating = false; // inside VULKAN_CreateDevice (not the driver probe)
static VkImage sm3dl_xr_wrap_image = VK_NULL_HANDLE;

// SDL defragments memory inside whichever thread's submit comes next (here the LCD present at
// VBlank): it copies each resource in an allocation to a new one and points the texture at the
// copy. A command buffer another thread is still recording (the game's uploads into a texture it
// just made) then writes the old image, which is thrown away, and the texture keeps a copy of
// memory nobody wrote yet. So it's off; SM3DL_SDL_DEFRAG=1 turns it back on for checks.
static bool sm3dl_defrag_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = SDL_getenv("SM3DL_SDL_DEFRAG");
        on = v && SDL_atoi(v) != 0;
    }
    return on != 0;
}
'''

EDITS = [
    # the hooks, after the file's own globals
    ('static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = NULL;\n',
     'static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = NULL;\n' + PREAMBLE),
    # the instance
    ('    vulkanResult = vkCreateInstance(&createInfo, NULL, &renderer->instance);\n',
     '    if (sm3dl_xr_hooked && sm3dl_xr_creating && sm3dl_xr_hooks.create_instance) {\n'
     '        vulkanResult = sm3dl_xr_hooks.create_instance(sm3dl_xr_hooks.user, vkGetInstanceProcAddr, &createInfo, &renderer->instance);\n'
     '    } else {\n'
     '        vulkanResult = vkCreateInstance(&createInfo, NULL, &renderer->instance);\n'
     '    }\n'),
    # the physical device: only the runtime's
    ('    // Any suitable device will do, but we\'d like the best\n    suitableIndex = -1;\n',
     '    // Any suitable device will do, but we\'d like the best\n    suitableIndex = -1;\n'
     '    VkPhysicalDevice sm3dl_xr_physical = VK_NULL_HANDLE;\n'
     '    if (sm3dl_xr_hooked && sm3dl_xr_creating && sm3dl_xr_hooks.physical_device) {\n'
     '        sm3dl_xr_physical = sm3dl_xr_hooks.physical_device(sm3dl_xr_hooks.user, renderer->instance);\n'
     '    }\n'),
    ('        Uint32 queueFamilyIndex;\n        Uint64 deviceRank;\n\n        if (!VULKAN_INTERNAL_IsDeviceSuitable(',
     '        Uint32 queueFamilyIndex;\n        Uint64 deviceRank;\n\n'
     '        if (sm3dl_xr_physical != VK_NULL_HANDLE && physicalDevices[i] != sm3dl_xr_physical) {\n'
     '            continue;\n'
     '        }\n'
     '        if (!VULKAN_INTERNAL_IsDeviceSuitable('),
    # the device
    ('    vulkanResult = renderer->vkCreateDevice(\n        renderer->physicalDevice,\n        &deviceCreateInfo,\n'
     '        NULL,\n        &renderer->logicalDevice);\n',
     '    if (sm3dl_xr_hooked && sm3dl_xr_creating && sm3dl_xr_hooks.create_device) {\n'
     '        vulkanResult = sm3dl_xr_hooks.create_device(sm3dl_xr_hooks.user, vkGetInstanceProcAddr, renderer->physicalDevice,\n'
     '                                                    &deviceCreateInfo, &renderer->logicalDevice);\n'
     '    } else {\n'
     '        vulkanResult = renderer->vkCreateDevice(\n            renderer->physicalDevice,\n            &deviceCreateInfo,\n'
     '            NULL,\n            &renderer->logicalDevice);\n'
     '    }\n'),
    # only the real device creation uses the hooks
    ('    renderer->allowedFramesInFlight = 2;\n\n    if (!VULKAN_INTERNAL_PrepareVulkan(renderer, &features, props)) {\n',
     '    renderer->allowedFramesInFlight = 2;\n\n    sm3dl_xr_creating = true;\n'
     '    bool sm3dl_prepared = VULKAN_INTERNAL_PrepareVulkan(renderer, &features, props);\n'
     '    sm3dl_xr_creating = sm3dl_prepared;\n'
     '    if (!sm3dl_prepared) {\n'),
    # a wrapped image: no allocation, no memory
    ('    vulkanResult = renderer->vkCreateImage(\n        renderer->logicalDevice,\n        &imageCreateInfo,\n'
     '        NULL,\n        &texture->image);\n',
     '    if (sm3dl_xr_wrap_image != VK_NULL_HANDLE) {\n'
     '        texture->image = sm3dl_xr_wrap_image;\n'
     '        vulkanResult = VK_SUCCESS;\n'
     '    } else {\n'
     '    vulkanResult = renderer->vkCreateImage(\n        renderer->logicalDevice,\n        &imageCreateInfo,\n'
     '        NULL,\n        &texture->image);\n'
     '    }\n'),
    ('    bindResult = VULKAN_INTERNAL_BindMemoryForImage(\n        renderer,\n        texture->image,\n'
     '        &texture->usedRegion);\n',
     '    bindResult = sm3dl_xr_wrap_image != VK_NULL_HANDLE ? 1 : VULKAN_INTERNAL_BindMemoryForImage(\n        renderer,\n'
     '        texture->image,\n        &texture->usedRegion);\n'),
    ('    texture->usedRegion->vulkanTexture = texture; // lol\n',
     '    if (texture->usedRegion) {\n        texture->usedRegion->vulkanTexture = texture; // lol\n    }\n'),
    # never destroy an image SDL didn't make
    ('    if (texture->image) {\n        renderer->vkDestroyImage(\n',
     '    if (texture->image && texture->usedRegion) {\n        renderer->vkDestroyImage(\n'),
    # no defragmenting (SM3DL_SDL_DEFRAG=1 brings it back, with a line per pass, for checks)
    ('            // Mark currently fragmented allocations for defrag\n'
     '            VULKAN_INTERNAL_MarkAllocationsForDefrag(renderer);\n',
     '            // Mark currently fragmented allocations for defrag\n'
     '            if (sm3dl_defrag_on()) {\n'
     '                VULKAN_INTERNAL_MarkAllocationsForDefrag(renderer);\n'
     '            }\n'),
    ('    renderer->defragInProgress = 1;\n    commandBuffer->isDefrag = 1;\n',
     '    renderer->defragInProgress = 1;\n    commandBuffer->isDefrag = 1;\n'
     '    SDL_Log("sm3dl: SDL moves an allocation (%u more to move)", renderer->allocationsToDefragCount - 1);\n'),
]

EPILOGUE = r'''
// ---- sm3dl: OpenXR entry points (src/sm3dl_sdl_xr.h) ----
bool SM3DL_SetVulkanXRHooks(const SM3DL_VulkanXRHooks *hooks)
{
    if (hooks) {
        sm3dl_xr_hooks = *hooks;
        sm3dl_xr_hooked = true;
    } else {
        SDL_zero(sm3dl_xr_hooks);
        sm3dl_xr_hooked = false;
    }
    return true;
}

bool SM3DL_GetVulkanHandles(SDL_GPUDevice *device, VkInstance *instance, VkPhysicalDevice *physical, VkDevice *logical,
                            Uint32 *queueFamily, Uint32 *queueIndex)
{
    if (!device || SDL_strcmp(SDL_GetGPUDeviceDriver(device), "vulkan") != 0) {
        return false;
    }
    VulkanRenderer *renderer = (VulkanRenderer *)device->driverData;
    *instance = renderer->instance;
    *physical = renderer->physicalDevice;
    *logical = renderer->logicalDevice;
    *queueFamily = renderer->queueFamilyIndex;
    *queueIndex = 0;
    return true;
}

void SM3DL_LockVulkanQueue(SDL_GPUDevice *device)
{
    SDL_LockMutex(((VulkanRenderer *)device->driverData)->submitLock);
}

void SM3DL_UnlockVulkanQueue(SDL_GPUDevice *device)
{
    SDL_UnlockMutex(((VulkanRenderer *)device->driverData)->submitLock);
}

// One at a time (it uses a global while the texture is made). The image keeps its owner; SDL moves
// it to its default layout once, as for any new texture, and tracks its layout from then on.
SDL_GPUTexture *SM3DL_WrapVulkanImage(SDL_GPUDevice *device, const SDL_GPUTextureCreateInfo *createinfo, VkImage image)
{
    static SDL_Mutex *lock = NULL;
    if (!lock) {
        lock = SDL_CreateMutex();
    }
    SDL_LockMutex(lock);
    sm3dl_xr_wrap_image = image;
    SDL_GPUTexture *texture = VULKAN_CreateTexture(device->driverData, createinfo);
    sm3dl_xr_wrap_image = VK_NULL_HANDLE;
    SDL_UnlockMutex(lock);
    return texture;
}
'''


def patch(text: str) -> str:
    for old, new in EDITS:
        if text.count(old) != 1:
            raise SystemExit(f'sdl_xr: anchor not found once: {old[:70]!r}')
        text = text.replace(old, new)
    return text + EPILOGUE


def main() -> int:
    src, dst = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    me = pathlib.Path(__file__).read_bytes()
    stamp = hashlib.sha256(me + (src / C).read_bytes()).hexdigest()
    mark = dst / '.sm3dl-xr'
    if mark.is_file() and mark.read_text() == stamp:
        return 0
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(src, dst, ignore=shutil.ignore_patterns('.git'))
    (dst / C).write_text(patch((src / C).read_text(encoding='utf-8')), encoding='utf-8')
    mark.write_text(stamp)
    print(f'sdl_xr: patched SDL copy in {dst}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
