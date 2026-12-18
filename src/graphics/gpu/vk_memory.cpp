// volk's loader and VMA, compiled once, for the Vulkan backend (docs/plans/vulkan-backend.md, D3).
#define VOLK_IMPLEMENTATION
#include <volk.h>

// Every Vulkan call VMA makes goes through the pointers volk loaded.
#define VMA_IMPLEMENTATION
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#include <vk_mem_alloc.h>
