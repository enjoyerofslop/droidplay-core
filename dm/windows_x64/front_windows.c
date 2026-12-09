// Windows 11 x64 front end (dm/windows_x64):
//   - Native Win32 window (1280x720 resizable, F11 borderless fullscreen, live FPS title)
//   - Vulkan VK_KHR_win32_surface + swapchain presenting gfx_vk.c's window texture (vkb_frame_lock)
//   - XInput (up to 4 pads, Nintendo position layout by default, DM_PAD_ABXY=label supported)
//   - Keyboard controls (WASD left stick, Arrows D-pad, Z/J=A, X/K=B, C/U=X, V/I=Y, Q=L, E=R, 1=ZL, 3=ZR, Enter=Plus, Tab=Minus)
// SPDX-License-Identifier: MIT

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xinput.h>

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dm.h"
#include "dm_input.h"
#include "front.h"
#include "game_profile.h"
#include "gfx_vk.h"
#include "nvn_obj.h"

void dm_focus_set(int st);
void dm_audio_suspend(int on);

// ---------- Front-end state & hooks ----------
void (*front_progress_hook)(const char *title, long done, long total);

static _Atomic uint64_t g_frames;
static _Atomic int g_quit;
static _Atomic int g_guest_done;
static int g_headless;
static double g_pic_aspect = 16.0 / 9.0;

static HWND g_hwnd;
static HINSTANCE g_hinst;
static int g_fullscreen;
static WINDOWPLACEMENT g_prev_wp = {sizeof(WINDOWPLACEMENT)};

// ---------- Vulkan swapchain state (owned by UI thread) ----------
static VkInstance g_inst;
static VkPhysicalDevice g_pd;
static VkDevice g_dev;
static VkQueue g_q;
static uint32_t g_qf;
static VkSurfaceKHR g_surf;
static VkSwapchainKHR g_sc;
static VkImage g_img[8];
static uint32_t g_nimg;
static VkFormat g_fmt;
static VkExtent2D g_ext2;
static int g_sc_srgb, g_sc_has_srgb;
static int g_sc_stale;
static uint64_t g_shown;
static VkCommandPool g_cpool;
static VkCommandBuffer g_cb;
static VkFence g_fence;
static VkSemaphore g_acq, g_done;

static int vk_bad(const char *call, VkResult r) {
    LOG("[RED] [win-vk] %s = %s (%d)", call, vk_result_str(r), (int)r);
    return 0;
}
#define VKC(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) return vk_bad(#x, r_); } while (0)

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

static void vk_probe(void) {
    VkPhysicalDeviceProperties pr;
    vkGetPhysicalDeviceProperties(g_pd, &pr);
    VkPhysicalDeviceDescriptorIndexingFeatures di = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES
    };
    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &di
    };
    vkGetPhysicalDeviceFeatures2(g_pd, &f2);
    VkPhysicalDeviceFeatures *f = &f2.features;
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(g_pd, NULL, &ne, NULL);
    VkExtensionProperties *e = (VkExtensionProperties *)calloc(ne ? ne : 1, sizeof *e);
    vkEnumerateDeviceExtensionProperties(g_pd, NULL, &ne, e);
    LOG("[win-vk] GPU: %s, API %u.%u.%u, driver %#x, vendor %#x device %#x",
        pr.deviceName, VK_API_VERSION_MAJOR(pr.apiVersion), VK_API_VERSION_MINOR(pr.apiVersion),
        VK_API_VERSION_PATCH(pr.apiVersion), pr.driverVersion, pr.vendorID, pr.deviceID);
    LOG("[win-vk] features: BC %d, ASTC %d, geom %d, storageWriteNoFmt %d, fragStores %d, indepBlend %d, depthClamp %d, logicOp %d, multiVP %d",
        f->textureCompressionBC, f->textureCompressionASTC_LDR, f->geometryShader,
        f->shaderStorageImageWriteWithoutFormat, f->fragmentStoresAndAtomics,
        f->independentBlend, f->depthClamp, f->logicOp, f->multiViewport);
    LOG("[win-vk] descIndexing: runtimeArr %d, partialBound %d, nonUniform %d; limits: maxImg2D %u, pushConst %u, sharedMem %u",
        di.runtimeDescriptorArray, di.descriptorBindingPartiallyBound,
        di.shaderSampledImageArrayNonUniformIndexing,
        pr.limits.maxImageDimension2D, pr.limits.maxPushConstantsSize, pr.limits.maxComputeSharedMemorySize);
    LOG("[win-vk] extensions (%u): swapchain %s, customBorder %s, divisor %s, extHostMem %s, bda %s",
        ne,
        has_ext(e, ne, "VK_KHR_swapchain") ? "yes" : "no",
        has_ext(e, ne, "VK_EXT_custom_border_color") ? "yes" : "no",
        (has_ext(e, ne, "VK_EXT_vertex_attribute_divisor") || has_ext(e, ne, "VK_KHR_vertex_attribute_divisor")) ? "yes" : "no",
        has_ext(e, ne, "VK_EXT_external_memory_host") ? "yes" : "no",
        has_ext(e, ne, "VK_KHR_buffer_device_address") ? "yes" : "no");
    free(e);
}

static int vk_init_device(void) {
    if (g_inst) return 1;
    vkb_ctx *c = vkb();
    if (!c || !c->has_surface || !c->has_swapchain) {
        LOG("[RED] [win-vk] Vulkan device has no Win32 surface/swapchain support");
        return 0;
    }
    g_inst = c->inst;
    g_pd = c->pd;
    g_dev = c->dev;
    g_q = c->q;
    g_qf = c->qf;
    vk_probe();
    VkCommandPoolCreateInfo pc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = g_qf
    };
    VKC(vkCreateCommandPool(g_dev, &pc, NULL, &g_cpool));
    VkCommandBufferAllocateInfo ca = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = g_cpool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    VKC(vkAllocateCommandBuffers(g_dev, &ca, &g_cb));
    VkFenceCreateInfo fc = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT
    };
    VKC(vkCreateFence(g_dev, &fc, NULL, &g_fence));
    VkSemaphoreCreateInfo sc = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VKC(vkCreateSemaphore(g_dev, &sc, NULL, &g_acq));
    VKC(vkCreateSemaphore(g_dev, &sc, NULL, &g_done));
    return 1;
}

static void vk_swapchain_down(void) {
    if (!g_dev) return;
    vkb_ctx *c = vkb();
    if (c) pthread_mutex_lock(&c->qmu);
    vkDeviceWaitIdle(g_dev);
    if (c) pthread_mutex_unlock(&c->qmu);
    if (g_sc) { vkDestroySwapchainKHR(g_dev, g_sc, NULL); g_sc = VK_NULL_HANDLE; }
}

static void vk_window_down(void) {
    vk_swapchain_down();
    if (g_surf && g_inst) { vkDestroySurfaceKHR(g_inst, g_surf, NULL); g_surf = VK_NULL_HANDLE; }
}

static int vk_swapchain_up(void) {
    if (!g_surf || !g_hwnd) return 0;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    uint32_t cw = rc.right > rc.left ? (uint32_t)(rc.right - rc.left) : 0;
    uint32_t ch = rc.bottom > rc.top ? (uint32_t)(rc.bottom - rc.top) : 0;
    if (cw == 0 || ch == 0) return 0;   // minimized

    VkSurfaceCapabilitiesKHR cap;
    VKC(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_pd, g_surf, &cap));
    if (cap.currentExtent.width != 0xFFFFFFFFu) {
        if (cap.currentExtent.width == 0 || cap.currentExtent.height == 0) return 0;
        g_ext2 = cap.currentExtent;
    } else {
        g_ext2.width = cw < cap.minImageExtent.width ? cap.minImageExtent.width
                     : cw > cap.maxImageExtent.width ? cap.maxImageExtent.width : cw;
        g_ext2.height = ch < cap.minImageExtent.height ? cap.minImageExtent.height
                      : ch > cap.maxImageExtent.height ? cap.maxImageExtent.height : ch;
    }

    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_pd, g_surf, &nf, NULL);
    VkSurfaceFormatKHR fm[64];
    if (nf > 64) nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_pd, g_surf, &nf, fm);
    if (!nf) return 0;

    g_fmt = fm[0].format;
    VkColorSpaceKHR cs = fm[0].colorSpace;
    g_sc_has_srgb = 0;
    for (uint32_t i = 0; i < nf; i++) {
        if (fm[i].format == VK_FORMAT_B8G8R8A8_SRGB || fm[i].format == VK_FORMAT_R8G8B8A8_SRGB) {
            g_sc_has_srgb = 1;
            break;
        }
    }
    const VkFormat pref_srgb[2] = {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB};
    const VkFormat pref_unorm[2] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
    const VkFormat *prefs = (g_sc_srgb && g_sc_has_srgb) ? pref_srgb : pref_unorm;
    int picked = 0;
    for (int p = 0; p < 2 && !picked; p++) {
        for (uint32_t i = 0; i < nf; i++) {
            if (fm[i].format == prefs[p] && fm[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                g_fmt = fm[i].format;
                cs = fm[i].colorSpace;
                picked = 1;
                break;
            }
        }
    }

    uint32_t min_img = cap.minImageCount < 3 ? 3 : cap.minImageCount;
    if (cap.maxImageCount && min_img > cap.maxImageCount) min_img = cap.maxImageCount;

    VkSurfaceTransformFlagBitsKHR xf =
        (cap.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
            : cap.currentTransform;
    VkCompositeAlphaFlagBitsKHR ca =
        (cap.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
            ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
            : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;

    VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;
    const char *vs = getenv("DM_VSYNC");
    if (vs && *vs == '0') pm = VK_PRESENT_MODE_IMMEDIATE_KHR;

    VkSwapchainCreateInfoKHR sc = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = g_surf,
        .minImageCount = min_img,
        .imageFormat = g_fmt,
        .imageColorSpace = cs,
        .imageExtent = g_ext2,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = xf,
        .compositeAlpha = ca,
        .presentMode = pm,
        .clipped = VK_TRUE
    };
    VKC(vkCreateSwapchainKHR(g_dev, &sc, NULL, &g_sc));
    g_nimg = 8;
    VKC(vkGetSwapchainImagesKHR(g_dev, g_sc, &g_nimg, g_img));
    LOG("[win-vk] swapchain %ux%u, %u images, format %d (%s)",
        g_ext2.width, g_ext2.height, g_nimg, (int)g_fmt,
        (g_fmt == VK_FORMAT_B8G8R8A8_SRGB || g_fmt == VK_FORMAT_R8G8B8A8_SRGB) ? "sRGB" : "UNORM");
    return 1;
}

static int vk_window_up(HWND hwnd) {
    if (!vk_init_device()) return 0;
    VkWin32SurfaceCreateInfoKHR si = {
        .sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
        .hinstance = (void *)g_hinst,
        .hwnd = (void *)hwnd
    };
    VKC(vkCreateWin32SurfaceKHR(g_inst, &si, NULL, &g_surf));
    VkBool32 ok = 0;
    vkGetPhysicalDeviceSurfaceSupportKHR(g_pd, g_qf, g_surf, &ok);
    if (!ok) {
        LOG("[RED] [win-vk] graphics queue family %u cannot present to Win32 surface", g_qf);
        return 0;
    }
    return vk_swapchain_up();
}

static int sc_encoding(VkFormat f) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("DM_VK_SC_SRGB");
        on = !(e && *e == '0');
    }
    int srgb = on && (f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB ||
                      f == VK_FORMAT_A8B8G8R8_SRGB_PACK32);
    if (srgb == g_sc_srgb || (srgb && !g_sc_has_srgb)) return 0;
    LOG("[win-vk] frame format %d is %s: recreating swapchain", (int)f, srgb ? "sRGB" : "UNORM");
    g_sc_srgb = srgb;
    g_sc_stale = 1;
    return 1;
}

static void sc_follow_window(void) {
    if (!g_hwnd || !g_surf) return;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    uint32_t cw = rc.right > rc.left ? (uint32_t)(rc.right - rc.left) : 0;
    uint32_t ch = rc.bottom > rc.top ? (uint32_t)(rc.bottom - rc.top) : 0;
    if (cw == 0 || ch == 0) return;
    if (!g_sc_stale && g_sc && cw == g_ext2.width && ch == g_ext2.height) return;
    g_sc_stale = 0;
    vk_swapchain_down();
    vk_swapchain_up();
    g_shown = 0;
}

// Present a frame from gfx_vk.c's shared texture; returns 1 if a new frame was presented.
static int frame_draw(void) {
    sc_follow_window();
    if (!g_sc) return 0;
    vkb_frame fr;
    if (!vkb_frame_lock(&fr)) return 0;
    if (fr.n == g_shown) {
        vkb_frame_unlock();
        return 0;
    }
    if (sc_encoding(fr.fmt)) {
        vkb_frame_unlock();
        return 0;
    }
    vkWaitForFences(g_dev, 1, &g_fence, VK_TRUE, UINT64_MAX);
    uint32_t idx = 0;
    VkResult r = vkAcquireNextImageKHR(g_dev, g_sc, 100000000ull, g_acq, VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        g_sc_stale = 1;
        vkb_frame_unlock();
        return 0;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        vkb_frame_unlock();
        return 0;
    }
    vkResetFences(g_dev, 1, &g_fence);
    vkResetCommandBuffer(g_cb, 0);

    VkCommandBufferBeginInfo cbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
    };
    vkBeginCommandBuffer(g_cb, &cbi);

    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = g_img[idx],
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}
    };
    vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &b);

    VkClearColorValue black = {{0.0f, 0.0f, 0.0f, 1.0f}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(g_cb, g_img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);

    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT
    };
    vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);

    int cw = fr.crop[2] > 0 ? fr.crop[2] : (int)fr.w;
    int ch = fr.crop[3] > 0 ? fr.crop[3] : (int)fr.h;
    double sx = (double)g_ext2.width / (double)cw;
    double sy = (double)g_ext2.height / (double)ch;
    double sc = sx < sy ? sx : sy;
    int dw = (int)(cw * sc), dh = (int)(ch * sc);
    int dx = ((int)g_ext2.width - dw) / 2, dy = ((int)g_ext2.height - dh) / 2;

    VkImageBlit bl = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .srcOffsets = {{fr.crop[0], fr.crop[1], 0}, {fr.crop[0] + cw, fr.crop[1] + ch, 1}},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstOffsets = {{dx, dy, 0}, {dx + dw, dy + dh, 1}}
    };
    if (fr.flip) {
        bl.srcOffsets[0].y = fr.crop[1] + ch;
        bl.srcOffsets[1].y = fr.crop[1];
    }
    vkCmdBlitImage(g_cb, fr.img, VK_IMAGE_LAYOUT_GENERAL, g_img[idx],
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);

    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 0, NULL, 1, &b);
    vkEndCommandBuffer(g_cb);

    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &g_acq,
        .pWaitDstStageMask = &ws,
        .commandBufferCount = 1,
        .pCommandBuffers = &g_cb,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &g_done
    };
    vkb_ctx *c = vkb();
    pthread_mutex_lock(&c->qmu);
    vkQueueSubmit(g_q, 1, &si, g_fence);
    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &g_done,
        .swapchainCount = 1,
        .pSwapchains = &g_sc,
        .pImageIndices = &idx
    };
    VkResult pr = vkQueuePresentKHR(g_q, &pi);
    pthread_mutex_unlock(&c->qmu);
    if (pr == VK_ERROR_OUT_OF_DATE_KHR) g_sc_stale = 1;

    vkWaitForFences(g_dev, 1, &g_fence, VK_TRUE, UINT64_MAX);
    g_shown = fr.n;
    vkb_frame_unlock();
    return 1;
}

// ---------- Input: Keyboard + XInput ----------
static uint64_t g_kb_btn;
static uint8_t g_kb_wasd[4];   // W, S, A, D

static void kb_publish(void) {
    int32_t lx = ((int)g_kb_wasd[3] - (int)g_kb_wasd[2]) * DM_STICK_MAX;
    int32_t ly = ((int)g_kb_wasd[0] - (int)g_kb_wasd[1]) * DM_STICK_MAX;
    dm_input_set(g_kb_btn, lx, ly, 0, 0);
}

static uint64_t vk_to_btn(WPARAM vk) {
    switch (vk) {
        case 'Z': case 'J': case VK_SPACE: return DM_BTN_A;
        case 'X': case 'K': case VK_BACK:  return DM_BTN_B;
        case 'C': case 'U':                return DM_BTN_X;
        case 'V': case 'I':                return DM_BTN_Y;
        case 'Q':                          return DM_BTN_L;
        case 'E':                          return DM_BTN_R;
        case '1':                          return DM_BTN_ZL;
        case '3':                          return DM_BTN_ZR;
        case 'F':                          return DM_BTN_LS;
        case 'R':                          return DM_BTN_RS;
        case VK_RETURN:                    return DM_BTN_PLUS;
        case VK_TAB:                       return DM_BTN_MINUS;
        case VK_LEFT:                      return DM_BTN_LEFT;
        case VK_UP:                        return DM_BTN_UP;
        case VK_RIGHT:                     return DM_BTN_RIGHT;
        case VK_DOWN:                      return DM_BTN_DOWN;
        default:                           return 0;
    }
}

typedef DWORD (WINAPI *PFN_XInputGetState)(DWORD, XINPUT_STATE *);
static PFN_XInputGetState g_xinput_get;
static int g_xinput_inited;

static int abxy_label_mode(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("DM_PAD_ABXY");
        v = e && !strcmp(e, "label");
    }
    return v;
}

static int32_t xi_axis(SHORT raw) {
    int v = (int)raw;
    if (v > -4000 && v < 4000) return 0;
    if (v < -DM_STICK_MAX) v = -DM_STICK_MAX;
    if (v > DM_STICK_MAX) v = DM_STICK_MAX;
    return (int32_t)v;
}

static void xinput_poll(void) {
    if (!g_xinput_inited) {
        g_xinput_inited = 1;
        HMODULE m = LoadLibraryA("xinput1_4.dll");
        if (!m) m = LoadLibraryA("xinput9_1_0.dll");
        if (m) g_xinput_get = (PFN_XInputGetState)(void *)GetProcAddress(m, "XInputGetState");
    }
    if (!g_xinput_get) return;

    int label = abxy_label_mode();
    uint32_t mask = 0;
    for (DWORD p = 0; p < 4; p++) {
        XINPUT_STATE st;
        if (g_xinput_get(p, &st) != ERROR_SUCCESS) continue;
        mask |= (1u << p);
        WORD w = st.Gamepad.wButtons;
        uint64_t b = 0;
        if (label) {
            if (w & XINPUT_GAMEPAD_A) b |= DM_BTN_A;
            if (w & XINPUT_GAMEPAD_B) b |= DM_BTN_B;
            if (w & XINPUT_GAMEPAD_X) b |= DM_BTN_X;
            if (w & XINPUT_GAMEPAD_Y) b |= DM_BTN_Y;
        } else {
            // Nintendo position layout: Xbox B (right) -> Switch A, Xbox A (bottom) -> Switch B
            if (w & XINPUT_GAMEPAD_B) b |= DM_BTN_A;
            if (w & XINPUT_GAMEPAD_A) b |= DM_BTN_B;
            if (w & XINPUT_GAMEPAD_Y) b |= DM_BTN_X;
            if (w & XINPUT_GAMEPAD_X) b |= DM_BTN_Y;
        }
        if (w & XINPUT_GAMEPAD_DPAD_UP)        b |= DM_BTN_UP;
        if (w & XINPUT_GAMEPAD_DPAD_DOWN)      b |= DM_BTN_DOWN;
        if (w & XINPUT_GAMEPAD_DPAD_LEFT)      b |= DM_BTN_LEFT;
        if (w & XINPUT_GAMEPAD_DPAD_RIGHT)     b |= DM_BTN_RIGHT;
        if (w & XINPUT_GAMEPAD_START)          b |= DM_BTN_PLUS;
        if (w & XINPUT_GAMEPAD_BACK)           b |= DM_BTN_MINUS;
        if (w & XINPUT_GAMEPAD_LEFT_THUMB)     b |= DM_BTN_LS;
        if (w & XINPUT_GAMEPAD_RIGHT_THUMB)    b |= DM_BTN_RS;
        if (w & XINPUT_GAMEPAD_LEFT_SHOULDER)  b |= DM_BTN_L;
        if (w & XINPUT_GAMEPAD_RIGHT_SHOULDER) b |= DM_BTN_R;
        if (st.Gamepad.bLeftTrigger > 48)      b |= DM_BTN_ZL;
        if (st.Gamepad.bRightTrigger > 48)     b |= DM_BTN_ZR;

        int32_t lx = xi_axis(st.Gamepad.sThumbLX);
        int32_t ly = xi_axis(st.Gamepad.sThumbLY);
        int32_t rx = xi_axis(st.Gamepad.sThumbRX);
        int32_t ry = xi_axis(st.Gamepad.sThumbRY);
        dm_pad_set_player((int)p, b, lx, ly, rx, ry);
    }
    dm_pad_players(mask);
}

static void toggle_fullscreen(HWND hwnd) {
    DWORD style = (DWORD)GetWindowLongPtrA(hwnd, GWL_STYLE);
    if (!g_fullscreen) {
        MONITORINFO mi = {sizeof(mi)};
        if (GetWindowPlacement(hwnd, &g_prev_wp) &&
            GetMonitorInfoA(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetWindowLongPtrA(hwnd, GWL_STYLE, style & ~(DWORD)WS_OVERLAPPEDWINDOW);
            SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            g_fullscreen = 1;
        }
    } else {
        SetWindowLongPtrA(hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(hwnd, &g_prev_wp);
        SetWindowPos(hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_fullscreen = 0;
    }
    g_sc_stale = 1;
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CLOSE:
            atomic_store(&g_quit, 1);
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            atomic_store(&g_quit, 1);
            PostQuitMessage(0);
            return 0;
        case WM_SIZE:
            g_sc_stale = 1;
            return 0;
        case WM_SETFOCUS:
            dm_focus_set(1);
            return 0;
        case WM_KILLFOCUS:
            g_kb_btn = 0;
            memset(g_kb_wasd, 0, sizeof g_kb_wasd);
            kb_publish();
            dm_focus_set(2);
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            if (wp == VK_F11 && !(lp & (1 << 30))) {
                toggle_fullscreen(hwnd);
                return 0;
            }
            if (wp == 'W') { g_kb_wasd[0] = 1; kb_publish(); return 0; }
            if (wp == 'S') { g_kb_wasd[1] = 1; kb_publish(); return 0; }
            if (wp == 'A') { g_kb_wasd[2] = 1; kb_publish(); return 0; }
            if (wp == 'D') { g_kb_wasd[3] = 1; kb_publish(); return 0; }
            uint64_t b = vk_to_btn(wp);
            if (b) { g_kb_btn |= b; kb_publish(); return 0; }
            break;
        }
        case WM_KEYUP:
        case WM_SYSKEYUP: {
            if (wp == 'W') { g_kb_wasd[0] = 0; kb_publish(); return 0; }
            if (wp == 'S') { g_kb_wasd[1] = 0; kb_publish(); return 0; }
            if (wp == 'A') { g_kb_wasd[2] = 0; kb_publish(); return 0; }
            if (wp == 'D') { g_kb_wasd[3] = 0; kb_publish(); return 0; }
            uint64_t b = vk_to_btn(wp);
            if (b) { g_kb_btn &= ~b; kb_publish(); return 0; }
            break;
        }
        default:
            break;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void enable_dpi_awareness(void) {
    HMODULE u32 = GetModuleHandleA("user32.dll");
    if (!u32) return;
    typedef BOOL (WINAPI *PFN_SetDpiCtx)(HANDLE);
    PFN_SetDpiCtx fn = (PFN_SetDpiCtx)(void *)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
    if (fn) fn((HANDLE)(intptr_t)-4);   // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
}

typedef struct { void (*fn)(void); } guest_arg;
static void *guest_thread_entry(void *p) {
    guest_arg *a = (guest_arg *)p;
    void (*fn)(void) = a->fn;
    free(a);
    fn();
    atomic_store(&g_guest_done, 1);
    return NULL;
}

static void set_title_utf8(HWND hwnd, const char *utf8) {
    if (!hwnd || !utf8) return;
    wchar_t wbuf[256];
    if (MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wbuf, 256) > 0) SetWindowTextW(hwnd, wbuf);
    else SetWindowTextA(hwnd, utf8);
}

static void win_atexit_save(void) {
    vkb_pipeline_cache_save();
}

void front_run(void (*guest)(void)) {
    atexit(win_atexit_save);
    const char *nw = getenv("DM_NO_WINDOW");
    if (nw && atoi(nw)) {
        g_headless = 1;
        LOG("[win-vk] DM_NO_WINDOW=1: running Vulkan offscreen without a Win32 window");
        guest();
        vkb_pipeline_cache_save();
        return;
    }

    enable_dpi_awareness();
    g_hinst = GetModuleHandleA(NULL);

    WNDCLASSEXA wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = g_hinst;
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = "DmWindowsX64Window";
    RegisterClassExA(&wc);

    int w = 1280, h = 720;
    const char *ws = getenv("DM_WINDOW_SIZE");
    if (ws) {
        int rw = 0, rh = 0;
        if (sscanf(ws, "%dx%d", &rw, &rh) == 2 && rw >= 320 && rh >= 240) { w = rw; h = rh; }
    }
    RECT rc = {0, 0, w, h};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);

    const char *prefix = getenv("DM_WINDOW_PREFIX");
    char title[256];
    if (prefix && *prefix) {
        snprintf(title, sizeof title, "%s - %s", prefix, DM_GAME_NAME);
    } else {
        snprintf(title, sizeof title, "%s", DM_GAME_NAME);
    }
    g_hwnd = CreateWindowExA(
        0, wc.lpszClassName, title, WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
        NULL, NULL, g_hinst, NULL);
    if (!g_hwnd) {
        LOG("[RED] [win-vk] CreateWindowExA failed (err=%lu), falling back to offscreen Vulkan",
            (unsigned long)GetLastError());
        g_headless = 1;
        guest();
        vkb_pipeline_cache_save();
        return;
    }
    ShowWindow(g_hwnd, SW_SHOW);
    set_title_utf8(g_hwnd, title);
    UpdateWindow(g_hwnd);

    if (!vk_window_up(g_hwnd)) {
        LOG("[RED] [win-vk] Vulkan window init failed; continuing offscreen");
    }

    guest_arg *ga = (guest_arg *)malloc(sizeof *ga);
    ga->fn = guest;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    pthread_t gth;
    if (pthread_create(&gth, &attr, guest_thread_entry, ga) != 0) {
        die("[win-vk] failed to start guest thread");
    }
    pthread_attr_destroy(&attr);

    uint64_t fps_t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    uint64_t fps_f0 = 0;

    while (!atomic_load(&g_quit) && !atomic_load(&g_guest_done)) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                atomic_store(&g_quit, 1);
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (atomic_load(&g_quit)) break;

        xinput_poll();
        int drew = frame_draw();
        vk_start_tick();

        uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        if (now - fps_t0 >= 1000000000ull) {
            uint64_t f1 = atomic_load(&g_frames);
            double fps = (double)(f1 - fps_f0) * 1e9 / (double)(now - fps_t0);
            if (prefix && *prefix) {
                snprintf(title, sizeof title, "%s - %s | %.1f FPS", prefix, DM_GAME_NAME, fps);
            } else {
                snprintf(title, sizeof title, "%s | %.1f FPS", DM_GAME_NAME, fps);
            }
            set_title_utf8(g_hwnd, title);
            fps_t0 = now;
            fps_f0 = f1;
        }
        if (!drew) Sleep(2);
    }

    vkb_pipeline_cache_save();
    if (atomic_load(&g_quit)) {
        LOG("[win-vk] window closed by user after %llu presented frames",
            (unsigned long long)atomic_load(&g_frames));
        vk_window_down();
        _exit(0);
    }
    pthread_join(gth, NULL);
    vk_window_down();
    if (g_hwnd) { DestroyWindow(g_hwnd); g_hwnd = NULL; }
}

// ---------- front.h & gfx_vk.c interface ----------
void *front_metal_layer(void) { return NULL; }
int front_has_window(void) { return !g_headless; }
int front_screen_max_fps(void) {
    HDC dc = GetDC(NULL);
    int hz = dc ? GetDeviceCaps(dc, VREFRESH) : 60;
    if (dc) ReleaseDC(NULL, dc);
    return hz > 0 ? hz : 60;
}
int front_display_pixels(int *w, int *h) {
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    if (sw <= 0 || sh <= 0) return 0;
    if (w) *w = sw;
    if (h) *h = sh;
    return 1;
}
int front_screen_variable_refresh(void) { return 0; }
int front_ctrl_support(int min, int max) { (void)min; (void)max; return -1; }
void front_screen_match(int fps) { (void)fps; }
void front_picture_shape(int w, int h) {
    if (w > 0 && h > 0) g_pic_aspect = (double)w / (double)h;
}
void front_progress(const char *title, long done, long total) {
    void (*hook)(const char *, long, long) = front_progress_hook;
    if (hook) { hook(title, done, total); return; }
    if (title) LOG("progress: %s %ld / %ld", title, done, total);
}
int front_text_input(const char *title, const char *sub, const char *guide, const char *initial,
                     int max_chars, char *out, int out_cap) {
    (void)title; (void)sub; (void)guide; (void)initial; (void)max_chars; (void)out; (void)out_cap;
    return -1;
}
void front_android_present(const tex_t *t, const int crop[4]) {
    (void)t; (void)crop;
    atomic_fetch_add(&g_frames, 1);
}
uint64_t front_vsync(uint64_t *refresh) {
    if (refresh) *refresh = 0;
    return 0;
}
