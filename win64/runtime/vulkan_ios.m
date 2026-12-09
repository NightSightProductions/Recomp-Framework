// Vulkan on iOS (experimental, docs/ios.md): the KosmicKrisp driver the app carries, opened without a loader.
//
// iOS has no Vulkan loader and no ICD files. `make kosmickrisp PLATFORM=ios` builds the driver alone, the app has
// it in its Frameworks folder, and vulkan.c's vk_open asks here for the function every Vulkan call is looked up
// through: the driver's vk_icdGetInstanceProcAddr, behind a few substitutions iOS needs.
// - The device's memory heap is reported as at most RT_VRAM_MB (default 2048) MB. The GPU's memory is the app's
//   memory there, and an app is stopped at about 6 GB; a game that sizes its pools from the heap (8 GB on an
//   iPhone) would take it all.
// - Submitting, presenting and acquiring wait while the app isn't active: iOS doesn't let a background app use the
//   GPU, and the driver loses the device when one does.
// - Each of those calls runs in an autorelease pool of its own: the game's threads have none, so what the driver
//   and Metal autorelease there (several objects a frame) was never freed.
// Built only for iOS (win64.mk); the Mac opens its driver through the loader as before.
//
// From yoshisuga's iOS port of DOOM (NightSightProductions/DOOM-Recomp pull request 4).
#include "rt.h"
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

static const uint64_t DEFAULT_VRAM_MB = 2048;

static PFN_vkGetInstanceProcAddr driver_get_instance_proc_addr;
static PFN_vkGetDeviceProcAddr driver_get_device_proc_addr;
static PFN_vkGetPhysicalDeviceMemoryProperties driver_memory_properties;
static PFN_vkGetPhysicalDeviceMemoryProperties2 driver_memory_properties2;
static PFN_vkQueueSubmit driver_submit;
static PFN_vkQueueSubmit2 driver_submit2;
static PFN_vkQueuePresentKHR driver_present;
static PFN_vkAcquireNextImageKHR driver_acquire;

// ---- the memory heap the game sees ----

static uint64_t largest_heap(void) {
    const char *setting = getenv("RT_VRAM_MB");
    uint64_t megabytes = setting && atoi(setting) > 0 ? (uint64_t)atoi(setting) : DEFAULT_VRAM_MB;
    return megabytes << 20;
}

static void limit_heaps(VkPhysicalDeviceMemoryProperties *properties) {
    for (uint32_t i = 0; i < properties->memoryHeapCount; i++)
        if (properties->memoryHeaps[i].size > largest_heap())
            properties->memoryHeaps[i].size = largest_heap();
}

static void VKAPI_CALL memory_properties(VkPhysicalDevice device, VkPhysicalDeviceMemoryProperties *properties) {
    driver_memory_properties(device, properties);
    limit_heaps(properties);
}

static void VKAPI_CALL memory_properties2(VkPhysicalDevice device, VkPhysicalDeviceMemoryProperties2 *properties) {
    driver_memory_properties2(device, properties);
    limit_heaps(&properties->memoryProperties);
}

// ---- no GPU work while the app isn't active ----

static pthread_mutex_t active_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t active_changed = PTHREAD_COND_INITIALIZER;
static int app_inactive;

static void set_app_active(int active) {
    pthread_mutex_lock(&active_lock);
    app_inactive = !active;
    pthread_cond_broadcast(&active_changed);
    pthread_mutex_unlock(&active_lock);
    rt_log("[vulkan] GPU work %s\n", active ? "resumed (the app is active)" : "paused (the app isn't active)");
}

static void wait_while_inactive(void) {
    pthread_mutex_lock(&active_lock);
    while (app_inactive)
        pthread_cond_wait(&active_changed, &active_lock);
    pthread_mutex_unlock(&active_lock);
}

static void watch_app_activity(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
      NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
      [center addObserverForName:UIApplicationWillResignActiveNotification
                          object:nil
                           queue:NSOperationQueue.mainQueue
                      usingBlock:^(NSNotification *note) {
                        (void)note;
                        set_app_active(0);
                      }];
      [center addObserverForName:UIApplicationDidBecomeActiveNotification
                          object:nil
                           queue:NSOperationQueue.mainQueue
                      usingBlock:^(NSNotification *note) {
                        (void)note;
                        set_app_active(1);
                      }];
    });
}

static VkResult VKAPI_CALL queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence) {
    wait_while_inactive();
    @autoreleasepool {
        return driver_submit(queue, count, submits, fence);
    }
}

static VkResult VKAPI_CALL queue_submit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *submits, VkFence fence) {
    wait_while_inactive();
    @autoreleasepool {
        return driver_submit2(queue, count, submits, fence);
    }
}

static VkResult VKAPI_CALL queue_present(VkQueue queue, const VkPresentInfoKHR *present) {
    wait_while_inactive();
    @autoreleasepool {
        return driver_present(queue, present);
    }
}

static VkResult VKAPI_CALL acquire_next_image(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                                              VkSemaphore semaphore, VkFence fence, uint32_t *index) {
    wait_while_inactive();
    @autoreleasepool {
        return driver_acquire(device, swapchain, timeout, semaphore, fence, index);
    }
}

// ---- what the loader answers itself ----
// Layers are the loader's: a driver doesn't list them, and without a loader there are none.

static VkResult VKAPI_CALL instance_layer_properties(uint32_t *count, VkLayerProperties *properties) {
    (void)properties;
    *count = 0;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL device_layer_properties(VkPhysicalDevice device, uint32_t *count,
                                                   VkLayerProperties *properties) {
    (void)device;
    (void)properties;
    *count = 0;
    return VK_SUCCESS;
}

// ---- the lookups ----

static PFN_vkVoidFunction VKAPI_CALL device_proc_addr(VkDevice device, const char *name);

// The driver's function, or the one here that stands in front of it.
static PFN_vkVoidFunction substitute(const char *name, PFN_vkVoidFunction found) {
    if (!found)
        return NULL;
    if (!strcmp(name, "vkGetDeviceProcAddr")) {
        driver_get_device_proc_addr = (PFN_vkGetDeviceProcAddr)found;
        return (PFN_vkVoidFunction)device_proc_addr;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties")) {
        driver_memory_properties = (PFN_vkGetPhysicalDeviceMemoryProperties)found;
        return (PFN_vkVoidFunction)memory_properties;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties2") ||
        !strcmp(name, "vkGetPhysicalDeviceMemoryProperties2KHR")) {
        driver_memory_properties2 = (PFN_vkGetPhysicalDeviceMemoryProperties2)found;
        return (PFN_vkVoidFunction)memory_properties2;
    }
    if (!strcmp(name, "vkQueueSubmit")) {
        driver_submit = (PFN_vkQueueSubmit)found;
        return (PFN_vkVoidFunction)queue_submit;
    }
    if (!strcmp(name, "vkQueueSubmit2") || !strcmp(name, "vkQueueSubmit2KHR")) {
        driver_submit2 = (PFN_vkQueueSubmit2)found;
        return (PFN_vkVoidFunction)queue_submit2;
    }
    if (!strcmp(name, "vkQueuePresentKHR")) {
        driver_present = (PFN_vkQueuePresentKHR)found;
        return (PFN_vkVoidFunction)queue_present;
    }
    if (!strcmp(name, "vkAcquireNextImageKHR")) {
        driver_acquire = (PFN_vkAcquireNextImageKHR)found;
        return (PFN_vkVoidFunction)acquire_next_image;
    }
    return found;
}

static PFN_vkVoidFunction VKAPI_CALL instance_proc_addr(VkInstance instance, const char *name) {
    if (!strcmp(name, "vkGetInstanceProcAddr"))
        return (PFN_vkVoidFunction)instance_proc_addr;
    if (!strcmp(name, "vkEnumerateInstanceLayerProperties"))
        return (PFN_vkVoidFunction)instance_layer_properties;
    if (!strcmp(name, "vkEnumerateDeviceLayerProperties"))
        return (PFN_vkVoidFunction)device_layer_properties;
    return substitute(name, driver_get_instance_proc_addr(instance, name));
}

static PFN_vkVoidFunction VKAPI_CALL device_proc_addr(VkDevice device, const char *name) {
    return substitute(name, driver_get_device_proc_addr(device, name));
}

// The app's KosmicKrisp, behind the substitutions above; NULL (and why, in the log) when it isn't there.
PFN_vkGetInstanceProcAddr vk_ios_open_driver(void) {
    NSString *frameworks = NSBundle.mainBundle.privateFrameworksPath;
    NSString *path = [frameworks stringByAppendingPathComponent:@"libvulkan_kosmickrisp.dylib"];
    void *driver = dlopen(path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
    if (!driver) {
        rt_log("[vulkan] no KosmicKrisp in the app (%s): build it with `make kosmickrisp PLATFORM=ios`\n", dlerror());
        return NULL;
    }
    driver_get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)dlsym(driver, "vk_icdGetInstanceProcAddr");
    if (!driver_get_instance_proc_addr) {
        rt_log("[vulkan] %s has no vk_icdGetInstanceProcAddr\n", path.fileSystemRepresentation);
        return NULL;
    }
    watch_app_activity();
    rt_log("[vulkan] driver %s (no loader on iOS)\n", path.fileSystemRepresentation);
    return instance_proc_addr;
}
