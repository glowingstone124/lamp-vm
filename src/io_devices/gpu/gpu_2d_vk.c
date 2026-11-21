#include "gpu_2d_vk.h"
#include <vulkan/vulkan.h>
#include <stdlib.h>
#include <string.h>
#include "gpu_2d_spv.h"

typedef struct mapped_buffer {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *mapped;
    int coherent;
} mapped_buffer_t;
struct gpu_2d_vk {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer command;
    VkFence fence;
    VkDescriptorSetLayout descriptor_layout;
    VkDescriptorPool descriptor_pool;
    VkDescriptorSet descriptors;
    VkPipelineLayout layout;
    VkPipeline pipeline;
    mapped_buffer_t input, output;
    char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    int failed;
};

static int mapped_create(gpu_2d_vk_t *v, mapped_buffer_t *b, VkDeviceSize bytes) {
    VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    if (vkCreateBuffer(v->device, &info, NULL, &b->buffer) != VK_SUCCESS) return 0;
    VkMemoryRequirements req;
    VkPhysicalDeviceMemoryProperties props;
    vkGetBufferMemoryRequirements(v->device, b->buffer, &req);
    vkGetPhysicalDeviceMemoryProperties(v->physical, &props);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = props.memoryTypes[i].propertyFlags;
        if (!(req.memoryTypeBits & (1u << i)) || !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
        type = i;
        if (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) break;
    }
    if (type == UINT32_MAX) return 0;
    b->coherent = (props.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size, .memoryTypeIndex = type};
    return vkAllocateMemory(v->device, &alloc, NULL, &b->memory) == VK_SUCCESS &&
        vkBindBufferMemory(v->device, b->buffer, b->memory, 0) == VK_SUCCESS &&
        vkMapMemory(v->device, b->memory, 0, VK_WHOLE_SIZE, 0, &b->mapped) == VK_SUCCESS;
}
static int has_extension(const VkExtensionProperties *props, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++) if (!strcmp(props[i].extensionName, name)) return 1;
    return 0;
}
static int create_pipeline(gpu_2d_vk_t *v, const uint32_t *code, size_t code_size, VkPipeline *out) {
    VkShaderModule shader;
    VkShaderModuleCreateInfo module = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = code_size, .pCode = code};
    if (vkCreateShaderModule(v->device, &module, NULL, &shader) != VK_SUCCESS) return 0;
    VkComputePipelineCreateInfo pipeline = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main"}, .layout = v->layout};
    VkResult status = vkCreateComputePipelines(v->device, VK_NULL_HANDLE, 1, &pipeline, NULL, out);
    vkDestroyShaderModule(v->device, shader, NULL);
    return status == VK_SUCCESS;
}

gpu_2d_vk_t *gpu_2d_vk_create(uint32_t max_pixels) {
    gpu_2d_vk_t *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    uint32_t count = 0;
    VkExtensionProperties *extensions = NULL;
    VkPhysicalDevice *devices = NULL;
    const char *instance_exts[1];
    uint32_t instance_ext_count = 0;
    VkInstanceCreateFlags instance_flags = 0;
    if (vkEnumerateInstanceExtensionProperties(NULL, &count, NULL) != VK_SUCCESS) goto fail;
    extensions = calloc(count ? count : 1u, sizeof(*extensions));
    if (!extensions || vkEnumerateInstanceExtensionProperties(NULL, &count, extensions) != VK_SUCCESS) goto fail;
    if (has_extension(extensions, count, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        instance_exts[instance_ext_count++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
        instance_flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
    free(extensions); extensions = NULL;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "LampVM 2D", .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo instance = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app, .flags = instance_flags,
        .enabledExtensionCount = instance_ext_count, .ppEnabledExtensionNames = instance_exts};
    if (vkCreateInstance(&instance, NULL, &v->instance) != VK_SUCCESS ||
        vkEnumeratePhysicalDevices(v->instance, &count, NULL) != VK_SUCCESS || !count) goto fail;
    devices = calloc(count, sizeof(*devices));
    if (!devices || vkEnumeratePhysicalDevices(v->instance, &count, devices) != VK_SUCCESS) goto fail;
    uint32_t family = UINT32_MAX;
    int best_score = -1;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t families = 0;
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(devices[i], &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ||
            props.limits.maxComputeWorkGroupInvocations < 256u ||
            props.limits.maxComputeWorkGroupSize[0] < 256u) continue;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families, NULL);
        VkQueueFamilyProperties *queues = calloc(families ? families : 1u, sizeof(*queues));
        if (!queues) continue;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families, queues);
        int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
            props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 0;
        for (uint32_t q = 0; q < families; q++) {
            if (queues[q].queueCount && (queues[q].queueFlags & VK_QUEUE_COMPUTE_BIT) && score > best_score) {
                best_score = score; v->physical = devices[i]; family = q;
                memcpy(v->name, props.deviceName, sizeof(v->name));
                break;
            }
        }
        free(queues);
    }
    free(devices); devices = NULL;
    if (!v->physical) goto fail;
    count = 0;
    if (vkEnumerateDeviceExtensionProperties(v->physical, NULL, &count, NULL) != VK_SUCCESS) goto fail;
    extensions = calloc(count ? count : 1u, sizeof(*extensions));
    if (!extensions || vkEnumerateDeviceExtensionProperties(v->physical, NULL, &count, extensions) != VK_SUCCESS) goto fail;
    const char *device_ext = "VK_KHR_portability_subset";
    uint32_t device_ext_count = has_extension(extensions, count, device_ext) ? 1u : 0u;
    free(extensions); extensions = NULL;
    float priority = 1.f;
    VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo device = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
        .enabledExtensionCount = device_ext_count, .ppEnabledExtensionNames = &device_ext};
    if (vkCreateDevice(v->physical, &device, NULL, &v->device) != VK_SUCCESS) goto fail;
    vkGetDeviceQueue(v->device, family, 0, &v->queue);
    if (!mapped_create(v, &v->input, (VkDeviceSize)max_pixels * 4u) ||
        !mapped_create(v, &v->output, (VkDeviceSize)max_pixels * 4u)) goto fail;
    VkDescriptorSetLayoutBinding bindings[2] = {
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo descriptors = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2, .pBindings = bindings};
    if (vkCreateDescriptorSetLayout(v->device, &descriptors, NULL, &v->descriptor_layout) != VK_SUCCESS) goto fail;
    VkPushConstantRange push = {.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .size = 24};
    VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &v->descriptor_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    if (vkCreatePipelineLayout(v->device, &layout, NULL, &v->layout) != VK_SUCCESS) goto fail;
    if (!create_pipeline(v, lamp_gpu_2d_spv, sizeof(lamp_gpu_2d_spv), &v->pipeline)) goto fail;
    VkDescriptorPoolSize size = {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 2};
    VkDescriptorPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size};
    if (vkCreateDescriptorPool(v->device, &pool, NULL, &v->descriptor_pool) != VK_SUCCESS) goto fail;
    VkDescriptorSetAllocateInfo sets = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = v->descriptor_pool, .descriptorSetCount = 1, .pSetLayouts = &v->descriptor_layout};
    if (vkAllocateDescriptorSets(v->device, &sets, &v->descriptors) != VK_SUCCESS) goto fail;
    VkDescriptorBufferInfo buffers[2] = {
        {.buffer = v->input.buffer, .range = VK_WHOLE_SIZE}, {.buffer = v->output.buffer, .range = VK_WHOLE_SIZE}};
    VkWriteDescriptorSet writes[2] = {0};
    for (uint32_t i = 0; i < 2; i++) writes[i] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v->descriptors, .dstBinding = i,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffers[i]};
    vkUpdateDescriptorSets(v->device, 2, writes, 0, NULL);
    VkCommandPoolCreateInfo commands = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
    if (vkCreateCommandPool(v->device, &commands, NULL, &v->pool) != VK_SUCCESS) goto fail;
    VkCommandBufferAllocateInfo command = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = v->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkAllocateCommandBuffers(v->device, &command, &v->command) != VK_SUCCESS ||
        vkCreateFence(v->device, &fence, NULL, &v->fence) != VK_SUCCESS) goto fail;
    return v;
fail:
    free(extensions); free(devices);
    gpu_2d_vk_destroy(v);
    return NULL;
}
void gpu_2d_vk_destroy(gpu_2d_vk_t *v) {
    if (!v) return;
    if (v->device) {
        (void)vkDeviceWaitIdle(v->device);
        if (v->fence) vkDestroyFence(v->device, v->fence, NULL);
        if (v->pool) vkDestroyCommandPool(v->device, v->pool, NULL);
        if (v->pipeline) vkDestroyPipeline(v->device, v->pipeline, NULL);
        if (v->layout) vkDestroyPipelineLayout(v->device, v->layout, NULL);
        if (v->descriptor_pool) vkDestroyDescriptorPool(v->device, v->descriptor_pool, NULL);
        if (v->descriptor_layout) vkDestroyDescriptorSetLayout(v->device, v->descriptor_layout, NULL);
        mapped_buffer_t *buffers[2] = {&v->input, &v->output};
        for (unsigned i = 0; i < 2; i++) {
            mapped_buffer_t *b = buffers[i];
            if (b->mapped) vkUnmapMemory(v->device, b->memory);
            if (b->buffer) vkDestroyBuffer(v->device, b->buffer, NULL);
            if (b->memory) vkFreeMemory(v->device, b->memory, NULL);
        }
        vkDestroyDevice(v->device, NULL);
    }
    if (v->instance) vkDestroyInstance(v->instance, NULL);
    free(v);
}
static int dispatch(gpu_2d_vk_t *v, VkPipeline pipeline, const uint32_t *params,
                    uint32_t param_bytes, uint32_t elements) {
    VkMappedMemoryRange input = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
        .memory = v->input.memory, .size = VK_WHOLE_SIZE};
    if (!v->input.coherent && vkFlushMappedMemoryRanges(v->device, 1, &input) != VK_SUCCESS) goto fail;
    if (vkResetCommandBuffer(v->command, 0) != VK_SUCCESS || vkResetFences(v->device, 1, &v->fence) != VK_SUCCESS) goto fail;
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vkBeginCommandBuffer(v->command, &begin) != VK_SUCCESS) goto fail;
    vkCmdBindPipeline(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->layout, 0, 1, &v->descriptors, 0, NULL);
    vkCmdPushConstants(v->command, v->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, param_bytes, params);
    vkCmdDispatch(v->command, (elements + 255u) / 256u, 1, 1);
    VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(v->command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
    if (vkEndCommandBuffer(v->command) != VK_SUCCESS) goto fail;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &v->command};
    if (vkQueueSubmit(v->queue, 1, &submit, v->fence) != VK_SUCCESS ||
        vkWaitForFences(v->device, 1, &v->fence, VK_TRUE, 5000000000ull) != VK_SUCCESS) goto fail;
    VkMappedMemoryRange output = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
        .memory = v->output.memory, .size = VK_WHOLE_SIZE};
    if (!v->output.coherent && vkInvalidateMappedMemoryRanges(v->device, 1, &output) != VK_SUCCESS) goto fail;
    return 1;
fail:
    v->failed = 1;
    return 0;
}
int gpu_2d_vk_execute(gpu_2d_vk_t *v, uint8_t *vram, uint32_t stride, const gpu_2d_job_t *j) {
    if (v->failed) return 0;
    uint32_t *src = v->input.mapped;
    if (j->op == GPU_2D_COPY) {
        for (uint32_t y = 0; y < j->height; y++)
            memcpy(src + y * j->width, vram + j->offset +
                ((size_t)(j->src_y + y) * stride + j->src_x) * 4u, (size_t)j->width * 4u);
    } else if (j->op == GPU_2D_RGB565) {
        for (uint32_t i = 0; i < j->src_width * j->src_height; i++)
            src[i] = j->source[i * 2u] | ((uint32_t)j->source[i * 2u + 1u] << 8);
    }
    uint32_t params[6] = {j->op, j->width, j->height, j->color, j->src_width, j->src_height};
    if (!dispatch(v, v->pipeline, params, sizeof(params), j->width * j->height)) return 0;
    for (uint32_t y = 0; y < j->height; y++)
        memcpy(vram + j->offset + ((size_t)(j->y + y) * stride + j->x) * 4u,
            (uint32_t *)v->output.mapped + y * j->width, (size_t)j->width * 4u);
    return 1;
}
const char *gpu_2d_vk_name(const gpu_2d_vk_t *v) { return v->name; }
