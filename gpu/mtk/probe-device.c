// SPDX-License-Identifier: GPL-3.0-or-later
//
// probe-mali: what a device's Vulkan driver offers metal2vulkan's floor, with and without
// libidroid_mali.so (gpu/mtk/mali_compat.c) in the way. It opens the loader by dlopen, so
// it needs no Vulkan at build time and reports the driver as the runtime would find it:
//
//   probe-mali [LOADER]
//
//     LOADER  defaults to libvulkan.so.1, the first name metal2vulkan's runtime opens a
//             loader by. Under LD_PRELOAD=libidroid_mali.so, or in a process where
//             gpu-host --mali has loaded it, that is the compat layer, and the answers
//             below are the emulated ones the runtime would get. Pass libvulkan.so to
//             open the system's loader itself and see the driver's honest answers.
//
// The floor it judges is the one metal2vulkan requires of a driver (gpu/README.md): the
// six features below plus VK_EXT_robustness2's nullDescriptor. A device that fails it
// draws on the CPU inside the Metal bundle; libidroid_mali.so exists to make the two it
// can stand in for (nullDescriptor and dualSrcBlend) pass.
//
// Exit: 0 the floor passes, 1 it does not, 2 the probe could not run (no loader, no
// instance, no device).
#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* yesno(int b) { return b ? "yes" : "NO"; }

int main(int argc, char** argv)
{
    int defaulted = argc <= 1;
    const char* loader = defaulted ? "libvulkan.so.1" : argv[1];
    void* h = dlopen(loader, RTLD_NOW);
    if (!h) {
        fprintf(stderr, "probe-mali: dlopen(%s): %s\n", loader, dlerror());
        return 2;
    }
    PFN_vkGetInstanceProcAddr gipa =
        (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
    if (!gipa) {
        fprintf(stderr, "probe-mali: %s exports no vkGetInstanceProcAddr\n", loader);
        return 2;
    }
    PFN_vkCreateInstance create =
        (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    if (!create) {
        fprintf(stderr, "probe-mali: no vkCreateInstance\n");
        return 2;
    }
    VkInstanceCreateInfo ci = {
        VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, NULL, 0, NULL, 0, NULL,
    };
    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = create(&ci, NULL, &inst);
    if (r != VK_SUCCESS || !inst) {
        fprintf(stderr, "probe-mali: vkCreateInstance: VkResult %d\n", (int)r);
        return 2;
    }
    PFN_vkDestroyInstance destroy =
        (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices enum_dev =
        (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkEnumerateDeviceExtensionProperties extq =
        (PFN_vkEnumerateDeviceExtensionProperties)
            gipa(inst, "vkEnumerateDeviceExtensionProperties");
    PFN_vkGetPhysicalDeviceFeatures2 f2q =
        (PFN_vkGetPhysicalDeviceFeatures2)gipa(inst, "vkGetPhysicalDeviceFeatures2");
    PFN_vkGetPhysicalDeviceProperties2 p2q =
        (PFN_vkGetPhysicalDeviceProperties2)gipa(inst, "vkGetPhysicalDeviceProperties2");
    PFN_vkGetPhysicalDeviceFeatures f1q =
        (PFN_vkGetPhysicalDeviceFeatures)gipa(inst, "vkGetPhysicalDeviceFeatures");

    uint32_t ndev = 0;
    if (enum_dev)
        enum_dev(inst, &ndev, NULL);
    if (ndev == 0) {
        fprintf(stderr, "probe-mali: no physical devices\n");
        return 2;
    }
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t one = 1;
    enum_dev(inst, &one, &phys);
    if (!phys) {
        fprintf(stderr, "probe-mali: vkEnumeratePhysicalDevices(1) gave no device\n");
        return 2;
    }

    VkPhysicalDeviceRobustness2FeaturesEXT r2 = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, NULL,
        VK_FALSE, VK_FALSE, VK_FALSE,
    };
    VkPhysicalDeviceFeatures2 f2;
    memset(&f2, 0, sizeof f2);
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &r2;
    if (f2q)
        f2q(phys, &f2);
    VkPhysicalDeviceDriverProperties dp;
    memset(&dp, 0, sizeof dp);
    dp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDeviceProperties2 p2;
    memset(&p2, 0, sizeof p2);
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    p2.pNext = &dp;
    if (p2q)
        p2q(phys, &p2);

    VkPhysicalDeviceFeatures feat;
    memset(&feat, 0, sizeof feat);
    if (f2q)
        feat = f2.features;
    else if (f1q)
        f1q(phys, &feat);

    int have_r2_ext = 0;
    if (extq) {
        uint32_t n = 0;
        extq(phys, NULL, &n, NULL);
        VkExtensionProperties* list = n ? calloc(n, sizeof *list) : NULL;
        if (list) {
            uint32_t got = n;
            if (extq(phys, NULL, &got, list) == VK_SUCCESS) {
                for (uint32_t i = 0; i < got; i++)
                    if (!strcmp(list[i].extensionName,
                                VK_EXT_ROBUSTNESS_2_EXTENSION_NAME))
                        have_r2_ext = 1;
            }
            free(list);
        }
    }

    uint32_t api = p2.properties.apiVersion;
    printf("loader:  %s%s\n", loader,
           defaulted ? " (the runtime's own name)" : "");
    printf("device:  %s (Vulkan %u.%u.%u)\n", p2.properties.deviceName,
           VK_VERSION_MAJOR(api), VK_VERSION_MINOR(api), VK_VERSION_PATCH(api));
    printf("driver:  %s %s\n", dp.driverName, dp.driverInfo);
    printf("ext:     VK_EXT_robustness2 %s\n", yesno(have_r2_ext));
    printf("feat:    nullDescriptor %s, robustImageAccess2 %s, "
           "robustBufferAccess2 %s\n",
           yesno(r2.nullDescriptor), yesno(r2.robustImageAccess2),
           yesno(r2.robustBufferAccess2));
    printf("         dualSrcBlend %s, logicOp %s, sampleRateShading %s, "
           "tessellationShader %s\n",
           yesno(feat.dualSrcBlend), yesno(feat.logicOp),
           yesno(feat.sampleRateShading), yesno(feat.tessellationShader));
    printf("         largePoints %s, depthClamp %s, occlusionQueryPrecise %s\n",
           yesno(feat.largePoints), yesno(feat.depthClamp),
           yesno(feat.occlusionQueryPrecise));
    printf("limits:  maxFragmentDualSrcAttachments %u\n",
           p2.properties.limits.maxFragmentDualSrcAttachments);

    int floor = feat.dualSrcBlend && feat.sampleRateShading &&
                feat.tessellationShader && feat.largePoints && feat.depthClamp &&
                feat.occlusionQueryPrecise && have_r2_ext && r2.nullDescriptor;
    printf("M2V floor: %s\n", floor ? "PASS" : "FAIL");
    if (!floor) {
        printf("missing:");
        if (!have_r2_ext || !r2.nullDescriptor)
            printf(" VK_EXT_robustness2::nullDescriptor");
        if (!feat.dualSrcBlend)
            printf(" dualSrcBlend");
        if (!feat.sampleRateShading)
            printf(" sampleRateShading");
        if (!feat.tessellationShader)
            printf(" tessellationShader");
        if (!feat.largePoints)
            printf(" largePoints");
        if (!feat.depthClamp)
            printf(" depthClamp");
        if (!feat.occlusionQueryPrecise)
            printf(" occlusionQueryPrecise");
        printf("\n");
        if (defaulted)
            printf("run gpu-host with --mali: libidroid_mali.so stands in for "
                   "what it can\n");
    }
    if (destroy)
        destroy(inst, NULL);
    dlclose(h);
    return floor ? 0 : 1;
}