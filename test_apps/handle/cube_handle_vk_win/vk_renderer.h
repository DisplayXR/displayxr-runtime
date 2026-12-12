// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Vulkan rendering for cube and grid
 */

#pragma once

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <DirectXMath.h>
#include <vector>
#include <vk_frame_ring.h>

#include "dxr_stylus.h" // --stylus draw list (test_apps/common)

struct VkRenderer {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkQueue graphicsQueue = VK_NULL_HANDLE;
    uint32_t queueFamilyIndex = 0;

    // Render pass (clears attachments, single pass renders all eyes)
    VkRenderPass renderPass = VK_NULL_HANDLE;

    // Pipeline layouts + pipelines
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;      // Grid: 64-byte push constants
    VkPipelineLayout cubePipelineLayout = VK_NULL_HANDLE;   // Cube: descriptor set + 128-byte push constants
    VkPipeline cubePipeline = VK_NULL_HANDLE;
    VkPipeline gridPipeline = VK_NULL_HANDLE;

    // Textures (basecolor, normal, AO)
    VkImage texImages[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDeviceMemory texMemory[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkImageView texViews[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkSampler texSampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout descriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
    bool texturesLoaded = false;

    // Cube geometry
    VkBuffer cubeVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory cubeVertexMemory = VK_NULL_HANDLE;
    VkBuffer cubeIndexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory cubeIndexMemory = VK_NULL_HANDLE;

    // Grid geometry
    VkBuffer gridVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory gridVertexMemory = VK_NULL_HANDLE;
    int gridVertexCount = 0;

    // Per-eye depth images
    VkImage depthImages[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDeviceMemory depthMemory[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkImageView depthViews[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};

    // Per-eye per-swapchain-image framebuffers and image views
    std::vector<VkImageView> swapchainImageViews[2];
    std::vector<VkFramebuffer> framebuffers[2];
    // The projection swapchain's images (eye-0 slot), for UploadViews().
    std::vector<VkImage> swapchainImages;

    // UploadViews() staging: host-visible buffers, each holding one view's bytes. An
    // entry is never rewritten (a frame in flight may still read it); a new
    // (contentId, size) gets a new entry, and a full cache is dropped after waitAll().
    struct UploadStaging {
        int contentId = -1;
        uint32_t w = 0, h = 0;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
    };
    std::vector<UploadStaging> uploadStaging;

    // Command pool + buffer for the init-time texture upload only.
    VkCommandPool commandPool = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;

    // INV-4.10 / #1917: N frames in flight, one submit per frame, never a wait
    // on the frame just submitted. Owns the per-frame command buffers + fences.
    dxr::VkFrameRing ring;

    // ADR-021 / INV-4.6: does this renderer emit SCENE-LINEAR? Latched once, at
    // InitializeVkRenderer(), from dxr::RenderSceneLinear() -- the pipelines bake
    // the matching `uLinearize` specialization constant, so the per-frame clear
    // colour must follow the SAME latched decision rather than re-reading the
    // environment and drifting out of step with the baked shaders.
    bool sceneLinear = false;

    // Scene state
    float cubeRotation = 0.0f;

    // `--stylus`: the pen RenderScene draws after the grid (null = none).
    const dxr::StylusDraws* stylusDraws = nullptr;
};

// Push constant data for grid: MVP matrix + color (64 bytes)
struct VkPushConstants {
    DirectX::XMFLOAT4X4 transform;
    float color[4];
};

// Push constant data for textured cube: MVP + model matrices (128 bytes)
struct VkCubePushConstants {
    DirectX::XMFLOAT4X4 mvp;
    DirectX::XMFLOAT4X4 model;
};

// Initialize Vulkan renderer (pipelines, geometry)
bool InitializeVkRenderer(VkRenderer& renderer, VkDevice device, VkPhysicalDevice physDevice,
    VkQueue queue, uint32_t queueFamilyIndex, VkFormat colorFormat);

// Create framebuffers for swapchain images
bool CreateSwapchainFramebuffers(VkRenderer& renderer, int eye,
    const VkImage* images, uint32_t count,
    uint32_t width, uint32_t height, VkFormat colorFormat);

// Update scene. spinSpeed (rad/s) is agent-settable via the set_spin
// MCP tool (#457).
void UpdateScene(VkRenderer& renderer, float deltaTime, float spinSpeed = 0.5f);

// Per-eye render parameters for single-pass SBS rendering
struct EyeRenderParams {
    uint32_t viewportX, viewportY, width, height;
    DirectX::XMMATRIX viewMatrix;
    DirectX::XMMATRIX projMatrix;
};

// Render all eyes in a single render pass (avoids LOAD_OP_LOAD issues).
// eyes: array of per-eye viewport/matrix params, eyeCount: number of eyes.
void RenderScene(
    VkRenderer& renderer,
    uint32_t imageIndex,
    uint32_t framebufferWidth, uint32_t framebufferHeight,
    const EyeRenderParams* eyes, int eyeCount,
    float zoomScale = 1.0f
);

// One view's pixels, copied as-is into the swapchain image (no shader, no colour conversion).
struct ViewUpload {
    uint32_t x, y, w, h;   // the view's rect in the swapchain image
    uint32_t layer;        // array layer (0 for a tiled swapchain)
    const uint8_t* px;     // w * h * 4 bytes, tightly packed, in the swapchain's byte order
    int contentId;         // same id + same size = same bytes, so its staging buffer is reused
};

// Copies whole views into swapchain image `imageIndex` in place of RenderScene: one ring
// frame (one submit, no wait), the image COLOR_ATTACHMENT_OPTIMAL before and after, as
// RenderScene leaves it. Returns false (nothing recorded) if a staging buffer cannot be made.
bool UploadViews(VkRenderer& renderer, uint32_t imageIndex, const ViewUpload* views, int count);

// Cleanup
void CleanupVkRenderer(VkRenderer& renderer);
