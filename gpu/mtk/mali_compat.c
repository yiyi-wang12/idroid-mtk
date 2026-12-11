// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * libidroid_mali.so: Vulkan compatibility shim for MediaTek Dimensity (Mali)
 * GPUs, so metal2vulkan's device floor passes on drivers that lack
 * VK_EXT_robustness2::nullDescriptor (or dual-source blending) without
 * touching metal2vulkan itself.
 *
 * Why this exists
 * ---------------
 * metal2vulkan (M2V, the Rust Metal->Vulkan backend under gpu/) refuses a
 * Vulkan device unless a fixed floor of features is present. The floor
 * includes, among others:
 *
 *   - VkPhysicalDeviceRobustness2FeaturesEXT::nullDescriptor  (VK_EXT_robustness2)
 *   - VkPhysicalDeviceFeatures::dualSrcBlend
 *
 * Several Mali drivers shipped with Dimensity SoCs (e.g. Mali-G720/G925 on
 * r44-era vendor stacks) do not implement VK_EXT_robustness2 at all, so M2V
 * falls back to CPU rendering even though the GPU is perfectly capable.
 *
 * This shim loads as a Vulkan loader replacement (soname libvulkan.so.1,
 * same trick as gpu/host/vulkan_shim.c) and does two things:
 *
 *   1. Spoofs the queries: it advertises VK_EXT_robustness2 with
 *      nullDescriptor=TRUE and dualSrcBlend=TRUE so M2V's floor check passes.
 *   2. Emulates the lies at use time:
 *        - null descriptor writes (VK_NULL_HANDLE buffers/image views/samplers/
 *          texel buffer views, via vkUpdateDescriptorSets, push descriptor
 *          sets, and descriptor update templates) are rewritten to small
 *          zero-filled stand-in objects created at vkCreateDevice time.
 *        - pipelines whose blend state uses SRC1 factors are rewritten to the
 *          first-source factor (SRC1_COLOR->SRC_COLOR etc.), which is what
 *          MaliBridge does for drivers without dualSrcBlend.
 *
 * What is reported HONESTLY (no lies): robustImageAccess2,
 * robustBufferAccess2, logicOp, and every other feature/extension. If the
 * driver already has nullDescriptor (e.g. Mali-G715 on r54p3+), the shim
 * detects it at vkCreateDevice and stays fully passive for that device.
 *
 * Design references (clean room; no code copied from any of them):
 *   - MaliBridge by ASEbrahim (GPL-3.0-or-later): nullDescriptor emulation
 *     and dualSrcBlend factor-rewrite approach on Mali drivers.
 *   - DroidDeck by David Cimo: general Vulkan-on-Adreno loader interposition
 *     patterns.
 *   - LeeGao's Vulkan shim work (MIT): LD_PRELOAD/dlopen loader indirection.
 * Interface names, struct layouts, and the soname trick are allowed per the
 * repo's clean-room policy (they document observed behavior, not code).
 *
 * Environment:
 *   IDROID_MALI_COMPAT=0   pure passthrough kill-switch (queries stay honest)
 *   IDROID_MALI_DEBUG=1    verbose logging
 * Log prefix: "libidroid_mali:".
 *
 * Known limits (documented, deliberate):
 *   - dualSrcBlend emulation rewrites SRC1 factors to the FIRST source factor.
 *     Pipelines that genuinely need two different sources on one attachment
 *     (rare in M2V output) are approximated. No second-output relocation is
 *     performed.
 *   - INPUT_ATTACHMENT and INLINE_UNIFORM_BLOCK nulls are logged and skipped.
 *   - Descriptor update template blobs: COMBINED_IMAGE_SAMPLER entries get
 *     both imageView and sampler stand-ins; partially-bound layouts are not
 *     filled in.
 *   - At most 4 VkDevices are tracked per process; vkCmdPushDescriptorSet2KHR
 *     / WithTemplate2KHR are not intercepted (M2V does not use them).
 *   - Stand-ins are created once per device with a transient command buffer;
 *     if creation fails the affected nulls are passed through (visible error).
 */

#define VK_NO_PROTOTYPES 1

#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ARRAY_SIZE(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ---------------------------------------------------------------- logging */

static int g_debug;

static void mlog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

static void mlog(const char* fmt, ...)
{
    va_list ap;
    fputs("libidroid_mali: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

#define LOG_ONCE(...)                                                          \
    do {                                                                       \
        static int once_ = 0;                                                 \
        if (!once_) {                                                         \
            once_ = 1;                                                        \
            mlog(__VA_ARGS__);                                                \
        }                                                                      \
    } while (0)

#define LOG_DBG(...)                                                          \
    do {                                                                      \
        if (g_debug)                                                          \
            mlog(__VA_ARGS__);                                                \
    } while (0)

/* ------------------------------------------------------- real loader hook */

static pthread_once_t g_load_once = PTHREAD_ONCE_INIT;
static void* g_real;                    /* handle of the real libvulkan.so   */
static PFN_vkGetInstanceProcAddr g_real_gipa;
static PFN_vkGetDeviceProcAddr g_real_gdpa;
static int g_disabled;                  /* IDROID_MALI_COMPAT=0              */
static VkInstance g_instance;           /* cached for real_gipa lookups      */

static void load_real(void)
{
    /* The real Android loader's soname is libvulkan.so; this library's
     * soname is libvulkan.so.1, so bionic name matching never recurses here
     * (same pattern as gpu/host/vulkan_shim.c, proven on Adreno 740). */
    g_real = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!g_real) {
        mlog("dlopen(\"libvulkan.so\") failed: %s, shim idle", dlerror());
        return;
    }
    g_real_gipa = (PFN_vkGetInstanceProcAddr)dlsym(g_real, "vkGetInstanceProcAddr");
    if (!g_real_gipa) {
        mlog("dlsym(vkGetInstanceProcAddr) failed, shim idle");
        return;
    }
    /* The loader exports vkGetDeviceProcAddr as a symbol. Asking for it
     * through vkGetInstanceProcAddr with a NULL instance is what Android
     * 17's loader answers NULL to, which left the device wrappers calling
     * a NULL pointer (the v0.0.3 crash on the G925). Symbol first, then
     * the NULL-instance query, then ensure_gdpa() once an instance exists. */
    g_real_gdpa = (PFN_vkGetDeviceProcAddr)dlsym(g_real, "vkGetDeviceProcAddr");
    if (!g_real_gdpa)
        g_real_gdpa = (PFN_vkGetDeviceProcAddr)g_real_gipa(NULL, "vkGetDeviceProcAddr");
    if (!g_real_gdpa)
        mlog("vkGetDeviceProcAddr unavailable through the loader; resolving it lazily");
    const char* off = getenv("IDROID_MALI_COMPAT");
    if (off && (!strcmp(off, "0") || !strcmp(off, "false") || !strcmp(off, "no")))
        g_disabled = 1;
    g_debug = getenv("IDROID_MALI_DEBUG") != NULL;
    if (g_debug)
        mlog("debug logging on");
}

static void ensure_loaded(void)
{
    pthread_once(&g_load_once, load_real);
}

static int shim_active(void)
{
    return g_real_gipa != NULL && !g_disabled;
}

/* Resolve a real function. g_instance is cached from vkCreateInstance and
 * from every vkGetInstanceProcAddr call that carries one. */
static PFN_vkVoidFunction real_gipa(const char* name)
{
    if (!g_real_gipa)
        return NULL;
    return g_real_gipa(g_instance, name);
}

/* vkGetDeviceProcAddr, resolved lazily: a valid instance's gipa hands it
 * out even where the NULL-instance query (and, on some loaders, the
 * symbol) does not. Called before the first device-level use; once set,
 * later calls return at once. */
static void ensure_gdpa(void)
{
    if (g_real_gdpa || !g_real_gipa)
        return;
    g_real_gdpa = (PFN_vkGetDeviceProcAddr)g_real_gipa(g_instance, "vkGetDeviceProcAddr");
    if (g_real_gdpa)
        mlog("vkGetDeviceProcAddr resolved through the instance");
}

/* ------------------------------------------------------- driver capability */

struct mali_caps {
    int valid;
    int have_robustness2_ext;
    int have_null_desc;
    int have_robust_image_access2;
    int have_robust_buffer_access2;
    int have_dual_src;
    int have_logic_op;
};

static struct mali_caps g_caps;
static VkPhysicalDevice g_caps_phys;
static pthread_mutex_t g_cmut = PTHREAD_MUTEX_INITIALIZER;

static void query_caps(VkPhysicalDevice phys)
{
    if (g_caps.valid && g_caps_phys == phys)
        return;
    pthread_mutex_lock(&g_cmut);
    if (g_caps.valid && g_caps_phys == phys) {
        pthread_mutex_unlock(&g_cmut);
        return;
    }
    struct mali_caps c = { 0 };

    PFN_vkEnumerateDeviceExtensionProperties enumerate_ext =
        (PFN_vkEnumerateDeviceExtensionProperties)
            real_gipa("vkEnumerateDeviceExtensionProperties");
    if (enumerate_ext) {
        uint32_t n = 0;
        if (enumerate_ext(phys, NULL, &n, NULL) == VK_SUCCESS && n > 0 && n < 4096) {
            VkExtensionProperties* list = calloc(n, sizeof(*list));
            if (list) {
                uint32_t got = n;
                enumerate_ext(phys, NULL, &got, list);
                for (uint32_t i = 0; i < got; i++)
                    if (!strcmp(list[i].extensionName,
                                VK_EXT_ROBUSTNESS_2_EXTENSION_NAME))
                        c.have_robustness2_ext = 1;
                free(list);
            }
        }
    }

    PFN_vkGetPhysicalDeviceFeatures2 features2 =
        (PFN_vkGetPhysicalDeviceFeatures2)real_gipa("vkGetPhysicalDeviceFeatures2");
    if (features2) {
        VkPhysicalDeviceRobustness2FeaturesEXT r2 = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
            NULL, VK_FALSE, VK_FALSE, VK_FALSE};
        VkPhysicalDeviceFeatures2 f2;
        memset(&f2, 0, sizeof f2);
        f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        f2.pNext = &r2;
        features2(phys, &f2); /* returns void; r2/f2 filled in place */
        c.have_null_desc = r2.nullDescriptor;
        c.have_robust_image_access2 = r2.robustImageAccess2;
        c.have_robust_buffer_access2 = r2.robustBufferAccess2;
        c.have_dual_src = f2.features.dualSrcBlend;
        c.have_logic_op = f2.features.logicOp;
    }

    /* Device name / API / driver string, for the one-shot log below. */
    PFN_vkGetPhysicalDeviceProperties2 properties2 =
        (PFN_vkGetPhysicalDeviceProperties2)real_gipa("vkGetPhysicalDeviceProperties2");
    char dev_name[256] = "?";
    char drv_name[256] = "?";
    char drv_info[256] = "?";
    uint32_t api = 0;
    if (properties2) {
        VkPhysicalDeviceDriverProperties dp;
        memset(&dp, 0, sizeof dp);
        dp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        VkPhysicalDeviceProperties2 p2;
        memset(&p2, 0, sizeof p2);
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &dp;
        properties2(phys, &p2); /* returns void */
        snprintf(dev_name, sizeof(dev_name), "%s", p2.properties.deviceName);
        snprintf(drv_name, sizeof(drv_name), "%s", dp.driverName);
        snprintf(drv_info, sizeof(drv_info), "%s", dp.driverInfo);
        api = p2.properties.apiVersion;
    }

    g_caps = c;
    g_caps.valid = 1;
    g_caps_phys = phys;
    pthread_mutex_unlock(&g_cmut);

    mlog("device: %s, driver %s %s, API %u.%u.%u", dev_name, drv_name,
         drv_info, VK_VERSION_MAJOR(api), VK_VERSION_MINOR(api),
         VK_VERSION_PATCH(api));
    mlog("caps: robustness2=%s nullDescriptor=%s robustImageAccess2=%s "
         "robustBufferAccess2=%s dualSrcBlend=%s logicOp=%s",
         c.have_robustness2_ext ? "yes" : "NO",
         c.have_null_desc ? "yes" : "NO",
         c.have_robust_image_access2 ? "yes" : "no",
         c.have_robust_buffer_access2 ? "yes" : "no",
         c.have_dual_src ? "yes" : "NO", c.have_logic_op ? "yes" : "no");
    if (!c.have_null_desc || !c.have_dual_src)
        mlog("emulating: nullDescriptor=%s dualSrcBlend=%s "
             "(robustImageAccess2/robustBufferAccess2/logicOp stay honest)",
             !c.have_null_desc ? "on" : "off",
             !c.have_dual_src ? "on" : "off");
}

/* ---------------------------------------------------------- device table */

struct real_fns {
    PFN_vkUpdateDescriptorSets update_descriptor_sets;
    PFN_vkUpdateDescriptorSetWithTemplateKHR update_with_template;
    PFN_vkCmdPushDescriptorSetKHR push_descriptor_set;
    PFN_vkCmdPushDescriptorSetWithTemplateKHR push_with_template;
    PFN_vkCreateGraphicsPipelines create_graphics_pipelines;
};

struct mali_dev {
    VkDevice dev;
    VkPhysicalDevice phys;
    int emulate_nulls;      /* driver lacks nullDescriptor: substitute stand-ins */
    int emulate_dual_src;   /* driver lacks dualSrcBlend: rewrite SRC1 factors   */
    struct real_fns real;
    /* stand-ins (VK_NULL_HANDLE when unavailable) */
    VkBuffer null_buf;
    VkImageView null_image_view;
    VkSampler null_sampler;
    VkBufferView null_texel_view;
};

#define MAX_DEVS 4
static struct mali_dev g_devs[MAX_DEVS];
static int g_ndev;
static pthread_mutex_t g_dmut = PTHREAD_MUTEX_INITIALIZER;

static struct mali_dev* find_dev(VkDevice dev)
{
    struct mali_dev* r = NULL;
    pthread_mutex_lock(&g_dmut);
    for (int i = 0; i < g_ndev; i++)
        if (g_devs[i].dev == dev) {
            r = &g_devs[i];
            break;
        }
    pthread_mutex_unlock(&g_dmut);
    return r;
}

/* ------------------------------------------------- descriptor update templates */

struct tpl_entry {
    VkDevice dev;
    VkDescriptorUpdateTemplate tpl;
    uint32_t n;
    VkDescriptorUpdateTemplateEntry* entries;
};

#define MAX_TPL 128
static struct tpl_entry g_tpls[MAX_TPL];
static int g_ntpl;
static pthread_mutex_t g_tmut = PTHREAD_MUTEX_INITIALIZER;

static void record_tpl(VkDevice dev, VkDescriptorUpdateTemplate tpl,
                       const VkDescriptorUpdateTemplateCreateInfo* ci)
{
    uint32_t n = ci->descriptorUpdateEntryCount;
    pthread_mutex_lock(&g_tmut);
    if (g_ntpl >= MAX_TPL) {
        pthread_mutex_unlock(&g_tmut);
        LOG_ONCE("template table full; blob patching off for new templates");
        return;
    }
    struct tpl_entry* te = &g_tpls[g_ntpl];
    te->dev = dev;
    te->tpl = tpl;
    te->n = 0;
    te->entries = NULL;
    if (n > 0 && ci->pDescriptorUpdateEntries) {
        VkDescriptorUpdateTemplateEntry* cp =
            malloc((size_t)n * sizeof(*cp));
        if (cp) {
            memcpy(cp, ci->pDescriptorUpdateEntries,
                   (size_t)n * sizeof(*cp));
            te->entries = cp;
            te->n = n;
        }
    }
    g_ntpl++;
    pthread_mutex_unlock(&g_tmut);
    LOG_DBG("recorded update template %p: %u entries", (void*)tpl, n);
}

static const struct tpl_entry* find_tpl(VkDescriptorUpdateTemplate tpl)
{
    const struct tpl_entry* r = NULL;
    pthread_mutex_lock(&g_tmut);
    for (int i = 0; i < g_ntpl; i++)
        if (g_tpls[i].tpl == tpl) {
            r = &g_tpls[i];
            break;
        }
    pthread_mutex_unlock(&g_tmut);
    return r;
}

static void remove_tpl(VkDescriptorUpdateTemplate tpl)
{
    pthread_mutex_lock(&g_tmut);
    for (int i = 0; i < g_ntpl; i++)
        if (g_tpls[i].tpl == tpl) {
            free(g_tpls[i].entries);
            g_tpls[i] = g_tpls[--g_ntpl];
            break;
        }
    pthread_mutex_unlock(&g_tmut);
}

static void drop_dev_templates(VkDevice dev)
{
    pthread_mutex_lock(&g_tmut);
    for (int i = 0; i < g_ntpl;) {
        if (g_tpls[i].dev == dev) {
            free(g_tpls[i].entries);
            g_tpls[i] = g_tpls[--g_ntpl];
        } else {
            i++;
        }
    }
    pthread_mutex_unlock(&g_tmut);
}

/* --------------------------------------------------- null-write patching */

/* Sub-arrays copied out of a write array, tracked so the caller can free
 * them in one go. Bounded: beyond MAX_SUBS further writes pass unpatched. */
struct write_scratch {
    VkWriteDescriptorSet* arr;
    void** subs;
    int nsub;
};

#define MAX_SUBS 64

static void scratch_init(struct write_scratch* sc)
{
    sc->arr = NULL;
    sc->subs = NULL;
    sc->nsub = 0;
}

static void scratch_free(struct write_scratch* sc)
{
    free(sc->arr);
    for (int i = 0; i < sc->nsub; i++)
        free(sc->subs[i]);
    free(sc->subs);
    scratch_init(sc);
}

static void* sub_copy(struct write_scratch* sc, const void* src, uint32_t count,
                      size_t esz)
{
    if (!sc->subs)
        sc->subs = calloc((size_t)MAX_SUBS, sizeof(void*));
    if (!sc->subs || sc->nsub >= MAX_SUBS) {
        LOG_ONCE("write scratch exhausted; later nulls pass through");
        return NULL;
    }
    void* p = malloc((size_t)count * esz);
    if (!p) {
        LOG_ONCE("write scratch OOM; later nulls pass through");
        return NULL;
    }
    memcpy(p, src, (size_t)count * esz);
    sc->subs[sc->nsub++] = p;
    return p;
}

/* Returns a freshly allocated, patched write array, or NULL when nothing
 * needed patching (caller still calls scratch_free; it is a no-op then). */
static VkWriteDescriptorSet* patch_writes(struct mali_dev* ds, uint32_t n,
                                          const VkWriteDescriptorSet* writes,
                                          struct write_scratch* sc)
{
    int need = 0;
    for (uint32_t i = 0; i < n; i++) {
        const VkWriteDescriptorSet* w = &writes[i];
        if (w->descriptorCount == 0)
            continue;
        switch (w->descriptorType) {
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            for (uint32_t j = 0; j < w->descriptorCount; j++)
                if (w->pBufferInfo && w->pBufferInfo[j].buffer == VK_NULL_HANDLE)
                    need = 1;
            break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            for (uint32_t j = 0; j < w->descriptorCount; j++)
                if (w->pTexelBufferView && w->pTexelBufferView[j] == VK_NULL_HANDLE)
                    need = 1;
            break;
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            for (uint32_t j = 0; j < w->descriptorCount; j++)
                if (w->pImageInfo && w->pImageInfo[j].imageView == VK_NULL_HANDLE)
                    need = 1;
            break;
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            for (uint32_t j = 0; j < w->descriptorCount; j++)
                if (w->pImageInfo &&
                    (w->pImageInfo[j].imageView == VK_NULL_HANDLE ||
                     w->pImageInfo[j].sampler == VK_NULL_HANDLE))
                    need = 1;
            break;
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            for (uint32_t j = 0; j < w->descriptorCount; j++)
                if (w->pImageInfo && w->pImageInfo[j].imageView == VK_NULL_HANDLE)
                    LOG_ONCE("null INPUT_ATTACHMENT passed through (no stand-in "
                             "for input attachments)");
            break;
        default:
            break;
        }
    }
    if (!need)
        return NULL;

    sc->arr = malloc((size_t)n * sizeof(*sc->arr));
    if (!sc->arr) {
        LOG_ONCE("write array copy OOM; passing through unpatched");
        return NULL;
    }
    memcpy(sc->arr, writes, (size_t)n * sizeof(*writes));

    for (uint32_t i = 0; i < n; i++) {
        VkWriteDescriptorSet* w = &sc->arr[i];
        if (w->descriptorCount == 0)
            continue;
        switch (w->descriptorType) {
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
            if (!w->pBufferInfo)
                break;
            int touched = 0;
            for (uint32_t j = 0; j < w->descriptorCount; j++)
                if (w->pBufferInfo[j].buffer == VK_NULL_HANDLE)
                    touched = 1;
            if (!touched)
                break;
            VkDescriptorBufferInfo* cp = sub_copy(
                sc, w->pBufferInfo, w->descriptorCount, sizeof(*cp));
            if (!cp)
                break;
            for (uint32_t j = 0; j < w->descriptorCount; j++)
                if (cp[j].buffer == VK_NULL_HANDLE) {
                    if (ds->null_buf)
                        cp[j].buffer = ds->null_buf;
                    else
                        LOG_ONCE("null buffer descriptor left null (no stand-in)");
                }
            w->pBufferInfo = cp;
            break;
        }
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
            if (!w->pTexelBufferView)
                break;
            int touched = 0;
            for (uint32_t j = 0; j < w->descriptorCount; j++)
                if (w->pTexelBufferView[j] == VK_NULL_HANDLE)
                    touched = 1;
            if (!touched)
                break;
            VkBufferView* cp = sub_copy(sc, w->pTexelBufferView,
                                        w->descriptorCount, sizeof(*cp));
            if (!cp)
                break;
            for (uint32_t j = 0; j < w->descriptorCount; j++)
                if (cp[j] == VK_NULL_HANDLE) {
                    if (ds->null_texel_view)
                        cp[j] = ds->null_texel_view;
                    else
                        LOG_ONCE("null texel buffer view left null (no stand-in)");
                }
            w->pTexelBufferView = cp;
            break;
        }
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
            if (!w->pImageInfo)
                break;
            int touched = 0;
            for (uint32_t j = 0; j < w->descriptorCount; j++)
                if (w->pImageInfo[j].imageView == VK_NULL_HANDLE)
                    touched = 1;
            if (!touched)
                break;
            VkDescriptorImageInfo* cp = sub_copy(
                sc, w->pImageInfo, w->descriptorCount, sizeof(*cp));
            if (!cp)
                break;
            for (uint32_t j = 0; j < w->descriptorCount; j++)
                if (cp[j].imageView == VK_NULL_HANDLE) {
                    if (ds->null_image_view)
                        cp[j].imageView = ds->null_image_view;
                    else
                        LOG_ONCE("null image view left null (no stand-in)");
                }
            w->pImageInfo = cp;
            break;
        }
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: {
            if (!w->pImageInfo)
                break;
            int touched = 0;
            for (uint32_t j = 0; j < w->descriptorCount; j++)
                if (w->pImageInfo[j].imageView == VK_NULL_HANDLE ||
                    w->pImageInfo[j].sampler == VK_NULL_HANDLE)
                    touched = 1;
            if (!touched)
                break;
            VkDescriptorImageInfo* cp = sub_copy(
                sc, w->pImageInfo, w->descriptorCount, sizeof(*cp));
            if (!cp)
                break;
            for (uint32_t j = 0; j < w->descriptorCount; j++) {
                if (cp[j].imageView == VK_NULL_HANDLE && ds->null_image_view)
                    cp[j].imageView = ds->null_image_view;
                if (cp[j].sampler == VK_NULL_HANDLE && ds->null_sampler)
                    cp[j].sampler = ds->null_sampler;
            }
            w->pImageInfo = cp;
            break;
        }
        default:
            break;
        }
    }
    return sc->arr;
}

/* Patch a descriptor-update-template data blob. Returns a fresh blob or
 * NULL when nothing needed patching. */
static void* patch_template_blob(struct mali_dev* ds,
                                 const struct tpl_entry* te, const void* data)
{
    size_t max_end = 0;
    for (uint32_t i = 0; i < te->n; i++) {
        const VkDescriptorUpdateTemplateEntry* e = &te->entries[i];
        size_t end = e->offset + (size_t)e->descriptorCount * e->stride;
        if (end > max_end)
            max_end = end;
    }
    if (max_end == 0 || !data)
        return NULL;
    uint8_t* blob = malloc(max_end);
    if (!blob) {
        LOG_ONCE("template blob copy OOM; passing through");
        return NULL;
    }
    memcpy(blob, data, max_end);
    int changed = 0;
    for (uint32_t i = 0; i < te->n; i++) {
        const VkDescriptorUpdateTemplateEntry* e = &te->entries[i];
        for (uint32_t j = 0; j < e->descriptorCount; j++) {
            uint8_t* slot = blob + e->offset + (size_t)j * e->stride;
            switch (e->descriptorType) {
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
                VkBuffer* p = (VkBuffer*)(void*)slot;
                if (*p == VK_NULL_HANDLE) {
                    if (ds->null_buf) {
                        *p = ds->null_buf;
                        changed = 1;
                    } else {
                        LOG_ONCE("template null buffer left null (no stand-in)");
                    }
                }
                break;
            }
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
                VkBufferView* p = (VkBufferView*)(void*)slot;
                if (*p == VK_NULL_HANDLE) {
                    if (ds->null_texel_view) {
                        *p = ds->null_texel_view;
                        changed = 1;
                    } else {
                        LOG_ONCE("template null texel view left null");
                    }
                }
                break;
            }
            case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
                VkImageView* p = (VkImageView*)(void*)slot;
                if (*p == VK_NULL_HANDLE) {
                    if (ds->null_image_view) {
                        *p = ds->null_image_view;
                        changed = 1;
                    } else {
                        LOG_ONCE("template null image view left null");
                    }
                }
                break;
            }
            case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: {
                VkDescriptorImageInfo* p = (VkDescriptorImageInfo*)(void*)slot;
                if (p->imageView == VK_NULL_HANDLE && ds->null_image_view) {
                    p->imageView = ds->null_image_view;
                    changed = 1;
                }
                if (p->sampler == VK_NULL_HANDLE && ds->null_sampler) {
                    p->sampler = ds->null_sampler;
                    changed = 1;
                }
                break;
            }
            case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
                LOG_ONCE("template null INPUT_ATTACHMENT skipped");
                break;
            default:
                break; /* INLINE_UNIFORM_BLOCK and friends: skipped */
            }
        }
    }
    if (!changed) {
        free(blob);
        return NULL;
    }
    return blob;
}

/* ------------------------------------------------- dual-src blend rewrite */

static VkBlendFactor first_source_factor(VkBlendFactor f)
{
    switch (f) {
    case VK_BLEND_FACTOR_SRC1_COLOR:
        return VK_BLEND_FACTOR_SRC_COLOR;
    case VK_BLEND_FACTOR_SRC1_ALPHA:
        return VK_BLEND_FACTOR_SRC_ALPHA;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR:
        return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA:
        return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    default:
        return f;
    }
}

static int attachment_uses_src1(const VkPipelineColorBlendAttachmentState* a)
{
    return a->srcColorBlendFactor == VK_BLEND_FACTOR_SRC1_COLOR ||
           a->srcColorBlendFactor == VK_BLEND_FACTOR_SRC1_ALPHA ||
           a->srcColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR ||
           a->srcColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA ||
           a->srcAlphaBlendFactor == VK_BLEND_FACTOR_SRC1_COLOR ||
           a->srcAlphaBlendFactor == VK_BLEND_FACTOR_SRC1_ALPHA ||
           a->srcAlphaBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR ||
           a->srcAlphaBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
}

static int info_needs_rewrite(const VkGraphicsPipelineCreateInfo* ci)
{
    if (!ci->pColorBlendState || ci->pColorBlendState->attachmentCount == 0 ||
        !ci->pColorBlendState->pAttachments)
        return 0;
    for (uint32_t a = 0; a < ci->pColorBlendState->attachmentCount; a++)
        if (attachment_uses_src1(&ci->pColorBlendState->pAttachments[a]))
            return 1;
    return 0;
}

/* ------------------------------------------------------- stand-in objects */

static void init_standins(struct mali_dev* ds)
{
    VkDevice dev = ds->dev;
    if (!g_real_gdpa)
        return;

    PFN_vkGetDeviceQueue p_get_queue =
        (PFN_vkGetDeviceQueue)g_real_gdpa(dev, "vkGetDeviceQueue");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties p_qfp =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)
            real_gipa("vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkCreateCommandPool p_create_pool =
        (PFN_vkCreateCommandPool)g_real_gdpa(dev, "vkCreateCommandPool");
    PFN_vkAllocateCommandBuffers p_alloc_cbs =
        (PFN_vkAllocateCommandBuffers)g_real_gdpa(dev, "vkAllocateCommandBuffers");
    PFN_vkBeginCommandBuffer p_begin =
        (PFN_vkBeginCommandBuffer)g_real_gdpa(dev, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer p_end =
        (PFN_vkEndCommandBuffer)g_real_gdpa(dev, "vkEndCommandBuffer");
    PFN_vkCmdUpdateBuffer p_update_buf =
        (PFN_vkCmdUpdateBuffer)g_real_gdpa(dev, "vkCmdUpdateBuffer");
    PFN_vkCmdClearColorImage p_clear_img =
        (PFN_vkCmdClearColorImage)g_real_gdpa(dev, "vkCmdClearColorImage");
    PFN_vkCmdPipelineBarrier p_barrier =
        (PFN_vkCmdPipelineBarrier)g_real_gdpa(dev, "vkCmdPipelineBarrier");
    PFN_vkQueueSubmit p_submit =
        (PFN_vkQueueSubmit)g_real_gdpa(dev, "vkQueueSubmit");
    PFN_vkQueueWaitIdle p_wait =
        (PFN_vkQueueWaitIdle)g_real_gdpa(dev, "vkQueueWaitIdle");
    PFN_vkDestroyCommandPool p_destroy_pool =
        (PFN_vkDestroyCommandPool)g_real_gdpa(dev, "vkDestroyCommandPool");
    PFN_vkCreateBuffer p_create_buf =
        (PFN_vkCreateBuffer)g_real_gdpa(dev, "vkCreateBuffer");
    PFN_vkGetBufferMemoryRequirements p_buf_req =
        (PFN_vkGetBufferMemoryRequirements)g_real_gdpa(dev, "vkGetBufferMemoryRequirements");
    PFN_vkAllocateMemory p_alloc_mem =
        (PFN_vkAllocateMemory)g_real_gdpa(dev, "vkAllocateMemory");
    PFN_vkBindBufferMemory p_bind_buf =
        (PFN_vkBindBufferMemory)g_real_gdpa(dev, "vkBindBufferMemory");
    PFN_vkCreateImage p_create_img =
        (PFN_vkCreateImage)g_real_gdpa(dev, "vkCreateImage");
    PFN_vkGetImageMemoryRequirements p_img_req =
        (PFN_vkGetImageMemoryRequirements)g_real_gdpa(dev, "vkGetImageMemoryRequirements");
    PFN_vkBindImageMemory p_bind_img =
        (PFN_vkBindImageMemory)g_real_gdpa(dev, "vkBindImageMemory");
    PFN_vkCreateImageView p_create_iv =
        (PFN_vkCreateImageView)g_real_gdpa(dev, "vkCreateImageView");
    PFN_vkCreateSampler p_create_samp =
        (PFN_vkCreateSampler)g_real_gdpa(dev, "vkCreateSampler");
    PFN_vkCreateBufferView p_create_bv =
        (PFN_vkCreateBufferView)g_real_gdpa(dev, "vkCreateBufferView");

    /* Pick a queue family: graphics first, then anything with a queue. */
    uint32_t family = 0;
    if (p_qfp) {
        VkQueueFamilyProperties props[8] = {{0}};
        uint32_t n = 8;
        p_qfp(ds->phys, &n, props); /* returns void; n is in/out */
        for (uint32_t i = 0; i < n && i < 8; i++)
            if (props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                family = i;
                break;
            }
    }
    VkQueue queue = VK_NULL_HANDLE;
    if (p_get_queue)
        p_get_queue(dev, family, 0, &queue);
    if (!queue || !p_create_pool || !p_alloc_cbs || !p_begin || !p_end ||
        !p_submit || !p_barrier) {
        mlog("stand-ins: missing core functions; null descriptors may fail");
        return;
    }

    VkCommandPoolCreateInfo pci = {
        VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
        VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, family};
    VkCommandPool pool = VK_NULL_HANDLE;
    if (p_create_pool(dev, &pci, NULL, &pool) != VK_SUCCESS) {
        mlog("stand-ins: command pool creation failed");
        return;
    }
    VkCommandBufferAllocateInfo cai = {
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
        VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (p_alloc_cbs(dev, &cai, &cb) != VK_SUCCESS) {
        mlog("stand-ins: command buffer allocation failed");
        if (p_destroy_pool)
            p_destroy_pool(dev, pool, NULL);
        return;
    }
    VkCommandBufferBeginInfo bi = {
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    if (p_begin(cb, &bi) != VK_SUCCESS) {
        mlog("stand-ins: command buffer begin failed");
        if (p_destroy_pool)
            p_destroy_pool(dev, pool, NULL);
        return;
    }

    /* One 256-byte zero buffer serves as the null for uniform, storage and
     * texel-buffer descriptors (usage flags cover all three). */
    static const uint32_t zero_buf[64] = {0};
    VkBufferCreateInfo bci = {
        VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 256,
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
            VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer null_buf = VK_NULL_HANDLE;
    if (p_create_buf && p_create_buf(dev, &bci, NULL, &null_buf) == VK_SUCCESS &&
        p_buf_req && p_alloc_mem && p_bind_buf && p_update_buf) {
        VkMemoryRequirements mr;
        p_buf_req(dev, null_buf, &mr);
        VkMemoryAllocateInfo mai = {
            VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, 0};
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (p_alloc_mem(dev, &mai, NULL, &mem) == VK_SUCCESS &&
            p_bind_buf(dev, null_buf, mem, 0) == VK_SUCCESS) {
            p_update_buf(cb, null_buf, 0, 256, zero_buf);
            ds->null_buf = null_buf;
            LOG_DBG("stand-in null_buf ready");
        }
    }
    if (!ds->null_buf)
        mlog("stand-ins: null buffer unavailable");

    /* 1x1 zeroed RGBA8 image -> null image view. */
    VkImageCreateInfo ici = {
        VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D,
        VK_FORMAT_R8G8B8A8_UNORM, {1, 1, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
        VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img = VK_NULL_HANDLE;
    if (p_create_img && p_create_img(dev, &ici, NULL, &img) == VK_SUCCESS &&
        p_img_req && p_alloc_mem && p_bind_img && p_clear_img) {
        VkMemoryRequirements mr;
        p_img_req(dev, img, &mr);
        VkMemoryAllocateInfo mai = {
            VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, 0};
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (p_alloc_mem(dev, &mai, NULL, &mem) == VK_SUCCESS &&
            p_bind_img(dev, img, mem, 0) == VK_SUCCESS) {
            VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageMemoryBarrier b1 = {
                VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
                VK_QUEUE_FAMILY_IGNORED, img, range};
            p_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL,
                      1, &b1);
            VkClearColorValue zero = {{0.0f, 0.0f, 0.0f, 0.0f}};
            p_clear_img(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero,
                        1, &range);
            VkImageMemoryBarrier b2 = {
                VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, range};
            p_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL,
                      1, &b2);
            /* img stays alive until device destruction; the view below
             * references it, so no handle needs storing. */
        }
    }

    if (p_create_iv && img != VK_NULL_HANDLE) {
        VkImageViewCreateInfo ivci = {
            VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img,
            VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
            {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
             VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (p_create_iv(dev, &ivci, NULL, &ds->null_image_view) == VK_SUCCESS)
            LOG_DBG("stand-in null_image_view ready");
    }
    if (!ds->null_image_view)
        mlog("stand-ins: null image view unavailable");

    if (p_create_samp) {
        VkSamplerCreateInfo sci = {
            VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, NULL, 0, VK_FILTER_LINEAR,
            VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_LINEAR,
            VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_REPEAT,
            VK_SAMPLER_ADDRESS_MODE_REPEAT, 0.0f, VK_FALSE, 1.0f, VK_FALSE,
            VK_COMPARE_OP_ALWAYS, 0.0f, 1000.0f,
            VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_FALSE};
        if (p_create_samp(dev, &sci, NULL, &ds->null_sampler) == VK_SUCCESS)
            LOG_DBG("stand-in null_sampler ready");
    }
    if (!ds->null_sampler)
        mlog("stand-ins: null sampler unavailable");

    if (p_create_bv && ds->null_buf != VK_NULL_HANDLE) {
        VkBufferViewCreateInfo bvci = {
            VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, ds->null_buf,
            VK_FORMAT_R32G32B32A32_UINT, 0, 64};
        if (p_create_bv(dev, &bvci, NULL, &ds->null_texel_view) == VK_SUCCESS)
            LOG_DBG("stand-in null_texel_view ready");
    }

    /* Submit the one-shot clear/update and tear the CB down. */
    if (p_end(cb) == VK_SUCCESS) {
        VkSubmitInfo si = {
            VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0,
            NULL};
        p_submit(queue, 1, &si, VK_NULL_HANDLE);
    }
    if (p_wait)
        p_wait(queue);
    if (p_destroy_pool)
        p_destroy_pool(dev, pool, NULL);
}

/* ------------------------------------------------------- instance wrappers */

static VkResult VKAPI_CALL my_vkCreateInstance(const VkInstanceCreateInfo* ci,
                                               const VkAllocationCallbacks* a,
                                               VkInstance* out)
{
    ensure_loaded();
    PFN_vkCreateInstance real = (PFN_vkCreateInstance)real_gipa("vkCreateInstance");
    if (!real)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = real(ci, a, out);
    if (r == VK_SUCCESS) {
        if (out)
            g_instance = *out;
        ensure_gdpa(); /* the instance is cached now; get vkGetDeviceProcAddr */
    }
    return r;
}

static VkResult VKAPI_CALL my_vkEnumerateInstanceVersion(uint32_t* out)
{
    ensure_loaded();
    PFN_vkEnumerateInstanceVersion real =
        (PFN_vkEnumerateInstanceVersion)real_gipa("vkEnumerateInstanceVersion");
    if (!real)
        return VK_ERROR_INITIALIZATION_FAILED;
    return real(out);
}

static VkResult VKAPI_CALL my_vkEnumerateInstanceExtensionProperties(
    const char* layer, uint32_t* count, VkExtensionProperties* props)
{
    ensure_loaded();
    PFN_vkEnumerateInstanceExtensionProperties real =
        (PFN_vkEnumerateInstanceExtensionProperties)
            real_gipa("vkEnumerateInstanceExtensionProperties");
    if (!real)
        return VK_ERROR_INITIALIZATION_FAILED;
    return real(layer, count, props);
}

static VkResult VKAPI_CALL my_vkEnumerateInstanceLayerProperties(
    uint32_t* count, VkLayerProperties* props)
{
    ensure_loaded();
    PFN_vkEnumerateInstanceLayerProperties real =
        (PFN_vkEnumerateInstanceLayerProperties)
            real_gipa("vkEnumerateInstanceLayerProperties");
    if (!real)
        return VK_ERROR_INITIALIZATION_FAILED;
    return real(count, props);
}

static VkResult VKAPI_CALL my_vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice phys, const char* layer, uint32_t* count,
    VkExtensionProperties* props)
{
    ensure_loaded();
    query_caps(phys);
    PFN_vkEnumerateDeviceExtensionProperties real =
        (PFN_vkEnumerateDeviceExtensionProperties)
            real_gipa("vkEnumerateDeviceExtensionProperties");
    if (!real)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!shim_active() || layer || g_caps.have_robustness2_ext || !count)
        return real(phys, layer, count, props);

    uint32_t asked = *count;
    VkResult r = real(phys, layer, count, props);
    if (r != VK_SUCCESS)
        return r;
    if (!props) {
        /* Count query: reserve one slot for the extension we advertise. */
        *count += 1;
        return r;
    }
    uint32_t filled = *count;
    if (filled < asked) {
        /* Caller allocated the extra slot we promised. */
        memcpy(props[filled].extensionName, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,
               strlen(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME) + 1);
        props[filled].specVersion = 1;
        *count = filled + 1;
    }
    return r;
}

static void VKAPI_CALL my_vkGetPhysicalDeviceFeatures(VkPhysicalDevice phys,
                                                      VkPhysicalDeviceFeatures* out)
{
    ensure_loaded();
    query_caps(phys);
    PFN_vkGetPhysicalDeviceFeatures real =
        (PFN_vkGetPhysicalDeviceFeatures)real_gipa("vkGetPhysicalDeviceFeatures");
    if (!real)
        return;
    real(phys, out);
    if (shim_active() && out && !g_caps.have_dual_src)
        out->dualSrcBlend = VK_TRUE;
}

static void VKAPI_CALL my_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice phys,
                                                       VkPhysicalDeviceFeatures2* out)
{
    ensure_loaded();
    query_caps(phys);
    PFN_vkGetPhysicalDeviceFeatures2 real =
        (PFN_vkGetPhysicalDeviceFeatures2)real_gipa("vkGetPhysicalDeviceFeatures2");
    if (!real)
        return;
    real(phys, out);
    if (!shim_active() || !out)
        return;
    if (!g_caps.have_dual_src)
        out->features.dualSrcBlend = VK_TRUE;
    for (void* p = out->pNext; p;) {
        VkBaseOutStructure* s = p;
        if (s->sType ==
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT &&
            !g_caps.have_null_desc)
            ((VkPhysicalDeviceRobustness2FeaturesEXT*)s)->nullDescriptor = VK_TRUE;
        p = s->pNext;
    }
}

static void VKAPI_CALL my_vkGetPhysicalDeviceProperties2(
    VkPhysicalDevice phys, VkPhysicalDeviceProperties2* out)
{
    ensure_loaded();
    query_caps(phys);
    PFN_vkGetPhysicalDeviceProperties2 real =
        (PFN_vkGetPhysicalDeviceProperties2)real_gipa("vkGetPhysicalDeviceProperties2");
    if (!real)
        return;
    real(phys, out);
    if (shim_active() && out && !g_caps.have_dual_src &&
        out->properties.limits.maxFragmentDualSrcAttachments == 0)
        out->properties.limits.maxFragmentDualSrcAttachments = 1;
}

/* --------------------------------------------------------- device wrappers */

static VkResult VKAPI_CALL my_vkCreateDevice(VkPhysicalDevice phys,
                                             const VkDeviceCreateInfo* ci,
                                             const VkAllocationCallbacks* a,
                                             VkDevice* out)
{
    ensure_loaded();
    ensure_gdpa();
    query_caps(phys);
    PFN_vkCreateDevice real = (PFN_vkCreateDevice)real_gipa("vkCreateDevice");
    if (!real)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!shim_active())
        return real(phys, ci, a, out);

    int emulate_nulls = (!g_caps.have_robustness2_ext || !g_caps.have_null_desc);
    int emulate_dual = !g_caps.have_dual_src;

    /* Sanitize the create info so the (lying) queries do not leak into a
     * device the driver would reject: drop the robustness2 extension and
     * clamp its feature struct, and clamp dualSrcBlend to the driver truth. */
    VkDeviceCreateInfo san = *ci;
    const char** exts = NULL;
    void* r2_copy = NULL;
    VkPhysicalDeviceFeatures feat_copy = {0};

    if (!g_caps.have_robustness2_ext && ci->enabledExtensionCount > 0) {
        int has = 0;
        for (uint32_t i = 0; i < ci->enabledExtensionCount; i++)
            if (!strcmp(ci->ppEnabledExtensionNames[i],
                        VK_EXT_ROBUSTNESS_2_EXTENSION_NAME))
                has = 1;
        if (has) {
            exts = malloc(ci->enabledExtensionCount * sizeof(*exts));
            if (exts) {
                uint32_t k = 0;
                for (uint32_t i = 0; i < ci->enabledExtensionCount; i++)
                    if (strcmp(ci->ppEnabledExtensionNames[i],
                               VK_EXT_ROBUSTNESS_2_EXTENSION_NAME))
                        exts[k++] = ci->ppEnabledExtensionNames[i];
                san.ppEnabledExtensionNames = exts;
                san.enabledExtensionCount = k;
            }
        }
    }

    if (ci->pNext) {
        const VkBaseInStructure* head = (const VkBaseInStructure*)ci->pNext;
        if (head->sType ==
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) {
            if (!g_caps.have_robustness2_ext) {
                san.pNext = (void*)head->pNext; /* drop the struct entirely */
            } else {
                VkPhysicalDeviceRobustness2FeaturesEXT* cp =
                    malloc(sizeof(*cp));
                if (cp) {
                    memcpy(cp, head, sizeof(*cp));
                    cp->pNext = (void*)head->pNext;
                    cp->nullDescriptor = g_caps.have_null_desc;
                    cp->robustImageAccess2 = g_caps.have_robust_image_access2;
                    cp->robustBufferAccess2 = g_caps.have_robust_buffer_access2;
                    san.pNext = cp;
                    r2_copy = cp;
                }
            }
        } else if (!g_caps.have_robustness2_ext) {
            /* A robustness2 struct deeper in the chain would meet a driver
             * that lacks the extension (VK_ERROR_FEATURE_NOT_PRESENT):
             * unlink it in place. The chain belongs to the caller and is
             * read no more once CreateDevice returns. */
            VkBaseInStructure* prev = NULL;
            for (VkBaseInStructure* s = (VkBaseInStructure*)head; s;
                 prev = s, s = (VkBaseInStructure*)s->pNext)
                if (s->sType ==
                        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT &&
                    prev) {
                    prev->pNext = s->pNext;
                    mlog("warning: unlinked a deep robustness2 struct from "
                         "the pNext chain");
                    break;
                }
        }
    }

    if (ci->pEnabledFeatures) {
        feat_copy = *ci->pEnabledFeatures;
        feat_copy.dualSrcBlend = g_caps.have_dual_src; /* clamp the lie */
        san.pEnabledFeatures = &feat_copy;
    }

    VkResult r = real(phys, &san, a, out);
    free(exts);
    free(r2_copy);
    if (r != VK_SUCCESS)
        return r;

    struct mali_dev ds = {0};
    ds.dev = *out;
    ds.phys = phys;
    ds.emulate_nulls = emulate_nulls;
    ds.emulate_dual_src = emulate_dual;
    if (g_real_gdpa) {
        ds.real.update_descriptor_sets =
            (PFN_vkUpdateDescriptorSets)g_real_gdpa(*out, "vkUpdateDescriptorSets");
        ds.real.update_with_template =
            (PFN_vkUpdateDescriptorSetWithTemplateKHR)
                g_real_gdpa(*out, "vkUpdateDescriptorSetWithTemplateKHR");
        if (!ds.real.update_with_template)
            ds.real.update_with_template =
                (PFN_vkUpdateDescriptorSetWithTemplateKHR)
                    g_real_gdpa(*out, "vkUpdateDescriptorSetWithTemplate");
        ds.real.push_descriptor_set =
            (PFN_vkCmdPushDescriptorSetKHR)
                g_real_gdpa(*out, "vkCmdPushDescriptorSetKHR");
        ds.real.push_with_template =
            (PFN_vkCmdPushDescriptorSetWithTemplateKHR)
                g_real_gdpa(*out, "vkCmdPushDescriptorSetWithTemplateKHR");
        ds.real.create_graphics_pipelines =
            (PFN_vkCreateGraphicsPipelines)
                g_real_gdpa(*out, "vkCreateGraphicsPipelines");
    } else {
        mlog("warning: vkGetDeviceProcAddr unavailable; descriptor writes "
             "will not reach the driver");
    }

    if (emulate_nulls)
        init_standins(&ds);

    pthread_mutex_lock(&g_dmut);
    if (g_ndev < MAX_DEVS) {
        g_devs[g_ndev++] = ds;
        pthread_mutex_unlock(&g_dmut);
        LOG_DBG("device registered: emulate_nulls=%d emulate_dual_src=%d",
                emulate_nulls, emulate_dual);
    } else {
        pthread_mutex_unlock(&g_dmut);
        mlog("warning: device table full (%d devices); new device untracked, "
             "null emulation off for it", MAX_DEVS);
    }
    return r;
}

static void VKAPI_CALL my_vkDestroyDevice(VkDevice dev,
                                          const VkAllocationCallbacks* a)
{
    pthread_mutex_lock(&g_dmut);
    for (int i = 0; i < g_ndev; i++)
        if (g_devs[i].dev == dev) {
            g_devs[i] = g_devs[--g_ndev];
            break;
        }
    pthread_mutex_unlock(&g_dmut);
    drop_dev_templates(dev);
    PFN_vkDestroyDevice real =
        (PFN_vkDestroyDevice)g_real_gdpa(dev, "vkDestroyDevice");
    if (real)
        real(dev, a);
}

static void VKAPI_CALL my_vkUpdateDescriptorSets(
    VkDevice device, uint32_t n, const VkWriteDescriptorSet* writes, uint32_t cn,
    const VkCopyDescriptorSet* copies)
{
    struct mali_dev* ds = find_dev(device);
    PFN_vkUpdateDescriptorSets real =
        ds ? ds->real.update_descriptor_sets : NULL;
    if (!real)
        real = (PFN_vkUpdateDescriptorSets)
                   g_real_gdpa(device, "vkUpdateDescriptorSets");
    if (!real)
        return;
    if (!ds || !ds->emulate_nulls || n == 0) {
        real(device, n, writes, cn, copies);
        return;
    }
    struct write_scratch sc;
    scratch_init(&sc);
    VkWriteDescriptorSet* pw = patch_writes(ds, n, writes, &sc);
    real(device, n, pw ? pw : writes, cn, copies);
    scratch_free(&sc);
}

static void VKAPI_CALL my_vkUpdateDescriptorSetWithTemplate(
    VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate tpl,
    const void* data)
{
    struct mali_dev* ds = find_dev(device);
    PFN_vkUpdateDescriptorSetWithTemplateKHR real =
        ds ? ds->real.update_with_template : NULL;
    if (!real)
        real = (PFN_vkUpdateDescriptorSetWithTemplateKHR)
                   g_real_gdpa(device, "vkUpdateDescriptorSetWithTemplateKHR");
    if (!real)
        real = (PFN_vkUpdateDescriptorSetWithTemplateKHR)
                   g_real_gdpa(device, "vkUpdateDescriptorSetWithTemplate");
    if (!real)
        return;
    if (!ds || !ds->emulate_nulls) {
        real(device, set, tpl, data);
        return;
    }
    const struct tpl_entry* te = find_tpl(tpl);
    if (!te || !data) {
        real(device, set, tpl, data);
        return;
    }
    void* blob = patch_template_blob(ds, te, data);
    real(device, set, tpl, blob ? blob : data);
    free(blob);
}

/* Push descriptor commands carry no VkDevice, so they are patched against
 * the most recently created tracked device. M2V creates exactly one device
 * per process; this assumption is documented in the file header. */
static struct mali_dev* current_dev(void)
{
    struct mali_dev* r = NULL;
    pthread_mutex_lock(&g_dmut);
    if (g_ndev > 0)
        r = &g_devs[g_ndev - 1];
    pthread_mutex_unlock(&g_dmut);
    return r;
}

static void VKAPI_CALL my_vkCmdPushDescriptorSetKHR(
    VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout,
    uint32_t set, uint32_t n, const VkWriteDescriptorSet* writes)
{
    struct mali_dev* ds = current_dev();
    PFN_vkCmdPushDescriptorSetKHR real = ds ? ds->real.push_descriptor_set : NULL;
    if (!real) {
        LOG_ONCE("push descriptor set with no tracked device; command dropped");
        return;
    }
    if (!ds->emulate_nulls || n == 0) {
        real(cb, bp, layout, set, n, writes);
        return;
    }
    struct write_scratch sc;
    scratch_init(&sc);
    VkWriteDescriptorSet* pw = patch_writes(ds, n, writes, &sc);
    real(cb, bp, layout, set, n, pw ? pw : writes);
    scratch_free(&sc);
}

static void VKAPI_CALL my_vkCmdPushDescriptorSetWithTemplateKHR(
    VkCommandBuffer cb, VkDescriptorUpdateTemplate tpl,
    VkPipelineLayout layout, uint32_t set, const void* data)
{
    struct mali_dev* ds = current_dev();
    PFN_vkCmdPushDescriptorSetWithTemplateKHR real =
        ds ? ds->real.push_with_template : NULL;
    if (!real) {
        LOG_ONCE("push descriptor set with template and no tracked device; "
                 "command dropped");
        return;
    }
    if (!ds->emulate_nulls) {
        real(cb, tpl, layout, set, data);
        return;
    }
    const struct tpl_entry* te = find_tpl(tpl);
    if (!te || !data) {
        real(cb, tpl, layout, set, data);
        return;
    }
    void* blob = patch_template_blob(ds, te, data);
    real(cb, tpl, layout, set, blob ? blob : data);
    free(blob);
}

static VkResult VKAPI_CALL my_vkCreateDescriptorUpdateTemplate(
    VkDevice device, const VkDescriptorUpdateTemplateCreateInfo* ci,
    const VkAllocationCallbacks* a, VkDescriptorUpdateTemplate* out)
{
    PFN_vkCreateDescriptorUpdateTemplateKHR real =
        (PFN_vkCreateDescriptorUpdateTemplateKHR)
            g_real_gdpa(device, "vkCreateDescriptorUpdateTemplateKHR");
    if (!real)
        real = (PFN_vkCreateDescriptorUpdateTemplateKHR)
                   g_real_gdpa(device, "vkCreateDescriptorUpdateTemplate");
    if (!real) {
        if (out)
            *out = VK_NULL_HANDLE;
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    VkResult r = real(device, ci, a, out);
    if (r == VK_SUCCESS && out)
        record_tpl(device, *out, ci);
    return r;
}

static void VKAPI_CALL my_vkDestroyDescriptorUpdateTemplate(
    VkDevice device, VkDescriptorUpdateTemplate tpl,
    const VkAllocationCallbacks* a)
{
    remove_tpl(tpl);
    PFN_vkDestroyDescriptorUpdateTemplateKHR real =
        (PFN_vkDestroyDescriptorUpdateTemplateKHR)
            g_real_gdpa(device, "vkDestroyDescriptorUpdateTemplateKHR");
    if (!real)
        real = (PFN_vkDestroyDescriptorUpdateTemplateKHR)
                   g_real_gdpa(device, "vkDestroyDescriptorUpdateTemplate");
    if (real)
        real(device, tpl, a);
}

static VkResult VKAPI_CALL my_vkCreateGraphicsPipelines(
    VkDevice device, VkPipelineCache cache, uint32_t n,
    const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* a,
    VkPipeline* outs)
{
    struct mali_dev* ds = find_dev(device);
    PFN_vkCreateGraphicsPipelines real =
        ds ? ds->real.create_graphics_pipelines : NULL;
    if (!real)
        real = (PFN_vkCreateGraphicsPipelines)
                   g_real_gdpa(device, "vkCreateGraphicsPipelines");
    if (!real)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!ds || !ds->emulate_dual_src || n == 0)
        return real(device, cache, n, infos, a, outs);

    int need = 0;
    for (uint32_t i = 0; i < n; i++)
        if (info_needs_rewrite(&infos[i])) {
            need = 1;
            break;
        }
    if (!need)
        return real(device, cache, n, infos, a, outs);

    VkGraphicsPipelineCreateInfo* ci = malloc((size_t)n * sizeof(*ci));
    uint8_t* rw = calloc((size_t)n, 1);
    if (!ci || !rw) {
        LOG_ONCE("pipeline copy OOM; passing through unrewritten");
        free(ci);
        free(rw);
        return real(device, cache, n, infos, a, outs);
    }
    memcpy(ci, infos, (size_t)n * sizeof(*infos));
    for (uint32_t i = 0; i < n; i++) {
        if (!info_needs_rewrite(&ci[i]))
            continue;
        const VkPipelineColorBlendStateCreateInfo* obs = ci[i].pColorBlendState;
        VkPipelineColorBlendStateCreateInfo* nbs = malloc(sizeof(*nbs));
        if (!nbs) {
            LOG_ONCE("blend state copy OOM; this pipeline unrewritten");
            continue;
        }
        *nbs = *obs;
        uint32_t ac = obs->attachmentCount;
        VkPipelineColorBlendAttachmentState* nat =
            malloc((size_t)ac * sizeof(*nat));
        if (!nat) {
            LOG_ONCE("attachment copy OOM; this pipeline unrewritten");
            free(nbs);
            continue;
        }
        memcpy(nat, obs->pAttachments, (size_t)ac * sizeof(*nat));
        for (uint32_t k = 0; k < ac; k++) {
            nat[k].srcColorBlendFactor = first_source_factor(nat[k].srcColorBlendFactor);
            nat[k].srcAlphaBlendFactor = first_source_factor(nat[k].srcAlphaBlendFactor);
        }
        nbs->pAttachments = nat;
        ci[i].pColorBlendState = nbs;
        rw[i] = 1;
    }
    VkResult r = real(device, cache, n, ci, a, outs);
    for (uint32_t i = 0; i < n; i++)
        if (rw[i]) {
            free((void*)ci[i].pColorBlendState->pAttachments);
            free((void*)ci[i].pColorBlendState);
        }
    free(ci);
    free(rw);
    return r;
}

/* ------------------------------------------------------ dispatch tables */

/* The tables below reference the exported entry points defined at the
 * bottom of this file. */
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance inst,
                                                               const char* name);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice dev,
                                                             const char* name);

struct fn_entry {
    const char* name;
    PFN_vkVoidFunction fn;
};

static const struct fn_entry g_instance_fns[] = {
    {"vkGetInstanceProcAddr", (PFN_vkVoidFunction)vkGetInstanceProcAddr},
    {"vkGetDeviceProcAddr", (PFN_vkVoidFunction)vkGetDeviceProcAddr},
    {"vkCreateInstance", (PFN_vkVoidFunction)my_vkCreateInstance},
    {"vkEnumerateInstanceVersion", (PFN_vkVoidFunction)my_vkEnumerateInstanceVersion},
    {"vkEnumerateInstanceExtensionProperties",
     (PFN_vkVoidFunction)my_vkEnumerateInstanceExtensionProperties},
    {"vkEnumerateInstanceLayerProperties",
     (PFN_vkVoidFunction)my_vkEnumerateInstanceLayerProperties},
    {"vkEnumerateDeviceExtensionProperties",
     (PFN_vkVoidFunction)my_vkEnumerateDeviceExtensionProperties},
    {"vkGetPhysicalDeviceFeatures",
     (PFN_vkVoidFunction)my_vkGetPhysicalDeviceFeatures},
    {"vkGetPhysicalDeviceFeatures2",
     (PFN_vkVoidFunction)my_vkGetPhysicalDeviceFeatures2},
    {"vkGetPhysicalDeviceProperties2",
     (PFN_vkVoidFunction)my_vkGetPhysicalDeviceProperties2},
    {"vkCreateDevice", (PFN_vkVoidFunction)my_vkCreateDevice},
};

static const struct fn_entry g_device_fns[] = {
    {"vkGetDeviceProcAddr", (PFN_vkVoidFunction)vkGetDeviceProcAddr},
    {"vkDestroyDevice", (PFN_vkVoidFunction)my_vkDestroyDevice},
    {"vkUpdateDescriptorSets", (PFN_vkVoidFunction)my_vkUpdateDescriptorSets},
    {"vkUpdateDescriptorSetWithTemplate",
     (PFN_vkVoidFunction)my_vkUpdateDescriptorSetWithTemplate},
    {"vkUpdateDescriptorSetWithTemplateKHR",
     (PFN_vkVoidFunction)my_vkUpdateDescriptorSetWithTemplate},
    {"vkCreateDescriptorUpdateTemplate",
     (PFN_vkVoidFunction)my_vkCreateDescriptorUpdateTemplate},
    {"vkCreateDescriptorUpdateTemplateKHR",
     (PFN_vkVoidFunction)my_vkCreateDescriptorUpdateTemplate},
    {"vkDestroyDescriptorUpdateTemplate",
     (PFN_vkVoidFunction)my_vkDestroyDescriptorUpdateTemplate},
    {"vkDestroyDescriptorUpdateTemplateKHR",
     (PFN_vkVoidFunction)my_vkDestroyDescriptorUpdateTemplate},
    {"vkCmdPushDescriptorSetKHR",
     (PFN_vkVoidFunction)my_vkCmdPushDescriptorSetKHR},
    {"vkCmdPushDescriptorSetWithTemplateKHR",
     (PFN_vkVoidFunction)my_vkCmdPushDescriptorSetWithTemplateKHR},
    {"vkCreateGraphicsPipelines",
     (PFN_vkVoidFunction)my_vkCreateGraphicsPipelines},
};

static PFN_vkVoidFunction lookup_fn(const struct fn_entry* tbl, int n,
                                    const char* name)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(tbl[i].name, name))
            return tbl[i].fn;
    return NULL;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance inst,
                                                               const char* name)
{
    ensure_loaded();
    if (inst)
        g_instance = inst; /* cache; benign race */
    if (!g_real_gipa)
        return NULL;
    if (shim_active()) {
        PFN_vkVoidFunction fn = lookup_fn(g_instance_fns, ARRAY_SIZE(g_instance_fns),
                                          name);
        if (!fn)
            fn = lookup_fn(g_device_fns, ARRAY_SIZE(g_device_fns), name);
        if (fn)
            return fn;
    }
    return g_real_gipa(inst, name);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice dev,
                                                             const char* name)
{
    ensure_loaded();
    ensure_gdpa();
    if (!g_real_gdpa)
        return NULL;
    if (shim_active()) {
        PFN_vkVoidFunction fn =
            lookup_fn(g_device_fns, ARRAY_SIZE(g_device_fns), name);
        if (fn) {
            /* Only hand out a wrapper when the driver really has the
             * function; otherwise report it missing, like the loader would. */
            if (!g_real_gdpa(dev, name))
                return NULL;
            return fn;
        }
    }
    return g_real_gdpa(dev, name);
}

/* ------------------------------------------- exported loader replacements */

VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(
    const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* a,
    VkInstance* out)
{
    return my_vkCreateInstance(ci, a, out);
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceVersion(uint32_t* out)
{
    return my_vkEnumerateInstanceVersion(out);
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(
    const char* layer, uint32_t* count, VkExtensionProperties* props)
{
    return my_vkEnumerateInstanceExtensionProperties(layer, count, props);
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(
    uint32_t* count, VkLayerProperties* props)
{
    return my_vkEnumerateInstanceLayerProperties(count, props);
}