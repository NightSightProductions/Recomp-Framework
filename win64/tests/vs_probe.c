// Runs a vertex shader (SPIR-V dumped with RT_VK_DUMP) on the bundled KosmicKrisp with a vertex layout given on
// the command line, for one vertex, and prints the vertex outputs (captured by a fragment shader that writes the
// chosen output location to a 1x1 RGBA32F target). Uniform buffers at set 0 bindings 0 and 1 hold a matrix placing
// the vertex 300 units from the eye; the vertex is drawn as a triangle covering the target. With MESA_KK_DEBUG=msl the
// driver prints the generated MSL.
//
//   cc -O1 -Ithird_party/vulkan/include win64/tests/vs_probe.c build/kosmickrisp/libvulkan.1.dylib -o build/vs_probe
//   VK_ICD_FILENAMES=build/kosmickrisp/kosmickrisp_icd.json build/vs_probe vs.spv fs.spv STRIDE loc:fmt:off... -- hexbytes
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// a failed Vulkan call ends the probe
#define CHECK(call)                                                                                                    \
    do {                                                                                                               \
        VkResult call_result = (call);                                                                                 \
        if (call_result) {                                                                                             \
            fprintf(stderr, "%s -> %d\n", #call, call_result);                                                         \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)
static VkDevice device;
static VkPhysicalDevice physical_device;
static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties memory_properties;
    vkGetPhysicalDeviceMemoryProperties(physical_device, &memory_properties);
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
        if ((bits >> i & 1) && (memory_properties.memoryTypes[i].propertyFlags & want) == want)
            return i;
    exit(1);
}
typedef struct {
    VkBuffer handle;
    VkDeviceMemory memory;
    void *mapped;
} Buf;
static Buf buffer(VkDeviceSize size, VkBufferUsageFlags usage) {
    Buf created;
    VkBufferCreateInfo create_info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage };
    CHECK(vkCreateBuffer(device, &create_info, NULL, &created.handle));
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device, created.handle, &requirements);
    VkMemoryAllocateInfo allocate_info = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size,
                                           .memoryTypeIndex = memory_type(requirements.memoryTypeBits, 6) };
    CHECK(vkAllocateMemory(device, &allocate_info, NULL, &created.memory));
    CHECK(vkBindBufferMemory(device, created.handle, created.memory, 0));
    CHECK(vkMapMemory(device, created.memory, 0, VK_WHOLE_SIZE, 0, &created.mapped));
    memset(created.mapped, 0, size);
    return created;
}
static VkShaderModule module(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        perror(path);
        exit(1);
    }
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    uint32_t *code = malloc((size_t)size);
    if (fread(code, 1, (size_t)size, file) != (size_t)size)
        exit(1);
    fclose(file);
    VkShaderModuleCreateInfo create_info = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = (size_t)size,
                                             .pCode = code };
    VkShaderModule shader_module;
    CHECK(vkCreateShaderModule(device, &create_info, NULL, &shader_module));
    return shader_module;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: vs_probe vs.spv fs.spv stride loc:fmt:off... -- hexbytes\n");
        return 2;
    }
    uint32_t stride = (uint32_t)atoi(argv[3]);
    VkVertexInputAttributeDescription attributes[16];
    uint32_t attribute_count = 0;
    int i = 4;
    for (; i < argc && strcmp(argv[i], "--"); i++) {
        unsigned location;
        unsigned format;
        unsigned offset;
        sscanf(argv[i], "%u:%u:%u", &location, &format, &offset);
        attributes[attribute_count++] = (VkVertexInputAttributeDescription){ location, 0, (VkFormat)format, offset };
    }
    const char *hex = i + 1 < argc ? argv[i + 1] : "";

    const char *instance_extensions[] = { VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME };
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo instance_info = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                           .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR,
                                           .pApplicationInfo = &app, .enabledExtensionCount = 1,
                                           .ppEnabledExtensionNames = instance_extensions };
    VkInstance instance;
    CHECK(vkCreateInstance(&instance_info, NULL, &instance));
    uint32_t device_count = 1;
    vkEnumeratePhysicalDevices(instance, &device_count, &physical_device);
    float priority = 1;
    VkDeviceQueueCreateInfo queue_info = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
                                           .pQueuePriorities = &priority };
    VkPhysicalDeviceVulkan13Features features13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                                    .dynamicRendering = VK_TRUE };
    VkDeviceCreateInfo device_info = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features13,
                                       .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info };
    CHECK(vkCreateDevice(physical_device, &device_info, NULL, &device));
    VkQueue queue;
    vkGetDeviceQueue(device, 0, 0, &queue);

    VkDescriptorSetLayoutBinding layout_bindings[2] = {
        { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL, NULL },
        { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL, NULL }
    };
    VkDescriptorSetLayoutCreateInfo set_layout_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                        .bindingCount = 2, .pBindings = layout_bindings };
    VkDescriptorSetLayout set_layout;
    CHECK(vkCreateDescriptorSetLayout(device, &set_layout_info, NULL, &set_layout));
    VkPipelineLayoutCreateInfo pipeline_layout_info = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                        .setLayoutCount = 1, .pSetLayouts = &set_layout };
    VkPipelineLayout pipeline_layout;
    CHECK(vkCreatePipelineLayout(device, &pipeline_layout_info, NULL, &pipeline_layout));

    VkPipelineShaderStageCreateInfo stages[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
          .module = module(argv[1]), .pName = "main" },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
          .module = module(argv[2]), .pName = "main" }
    };
    VkVertexInputBindingDescription vertex_binding = { 0, stride, VK_VERTEX_INPUT_RATE_VERTEX };
    VkPipelineVertexInputStateCreateInfo vertex_input = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                                          .vertexBindingDescriptionCount = 1,
                                                          .pVertexBindingDescriptions = &vertex_binding,
                                                          .vertexAttributeDescriptionCount = attribute_count,
                                                          .pVertexAttributeDescriptions = attributes };
    VkPipelineInputAssemblyStateCreateInfo input_assembly = {
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
    };
    VkViewport viewport = { 0, 0, 1, 1, 0, 1 };
    VkRect2D scissor = { { 0, 0 }, { 1, 1 } };
    VkPipelineViewportStateCreateInfo viewport_state = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                         .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1,
                                                         .pScissors = &scissor };
    VkPipelineRasterizationStateCreateInfo rasterization = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                             .lineWidth = 1 };
    VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                         .rasterizationSamples = 1 };
    VkPipelineColorBlendAttachmentState blend_attachment = { .colorWriteMask = 0xf };
    VkPipelineColorBlendStateCreateInfo color_blend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                        .attachmentCount = 1, .pAttachments = &blend_attachment };
    VkFormat color_format = VK_FORMAT_R32G32B32A32_SFLOAT;
    VkPipelineRenderingCreateInfo pipeline_rendering = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                                         .colorAttachmentCount = 1,
                                                         .pColorAttachmentFormats = &color_format };
    VkGraphicsPipelineCreateInfo pipeline_info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                                   .pNext = &pipeline_rendering,
                                                   .stageCount = 2,
                                                   .pStages = stages,
                                                   .pVertexInputState = &vertex_input,
                                                   .pInputAssemblyState = &input_assembly,
                                                   .pViewportState = &viewport_state,
                                                   .pRasterizationState = &rasterization,
                                                   .pMultisampleState = &multisample,
                                                   .pColorBlendState = &color_blend,
                                                   .layout = pipeline_layout };
    VkPipeline pipeline;
    CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline));

    // vertex: the given bytes; uniforms: binding 0 = mvp rows (x,y,z,w) such that the point lands at (0,0) with w = 300
    Buf vertex_buffer = buffer(256, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    Buf uniforms0 = buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    Buf uniforms1 = buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    // three copies of the vertex, as a triangle covering the 1x1 target (positions at offset 0, R32G32B32_SFLOAT)
    static const float triangle[3][3] = { { -1, -1, 0 }, { 3, -1, 0 }, { -1, 3, 0 } };
    for (int corner = 0; corner < 3; corner++) {
        uint8_t *vertex_bytes = (uint8_t *)vertex_buffer.mapped + corner * stride;
        for (size_t k = 0; hex[2 * k] && hex[2 * k + 1]; k++) {
            unsigned byte;
            sscanf(hex + 2 * k, "%2x", &byte);
            vertex_bytes[k] = (uint8_t)byte;
        }
        memcpy(vertex_bytes, triangle[corner], 12);
    }
    // clip = (300x, 300y, 150, 300): eye distance 300, depth 0.5
    float *matrix = uniforms0.mapped;
    matrix[0] = 300;
    matrix[5] = 300;
    matrix[11] = 150;
    matrix[15] = 300;
    matrix[16] = 1;
    // binding 1: fogparms, particlestscalebias
    float *constants = uniforms1.mapped;
    constants[1] = 1;
    constants[2] = 0;
    constants[4] = 1;
    constants[5] = 0;
    VkDescriptorPoolSize pool_size = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 };
    VkDescriptorPoolCreateInfo pool_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                             .poolSizeCount = 1, .pPoolSizes = &pool_size };
    VkDescriptorPool descriptor_pool;
    CHECK(vkCreateDescriptorPool(device, &pool_info, NULL, &descriptor_pool));
    VkDescriptorSetAllocateInfo set_allocate_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                      .descriptorPool = descriptor_pool, .descriptorSetCount = 1,
                                                      .pSetLayouts = &set_layout };
    VkDescriptorSet descriptor_set;
    CHECK(vkAllocateDescriptorSets(device, &set_allocate_info, &descriptor_set));
    VkDescriptorBufferInfo buffer_infos[2] = { { uniforms0.handle, 0, VK_WHOLE_SIZE },
                                               { uniforms1.handle, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet writes[2] = {
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = descriptor_set, .dstBinding = 0, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &buffer_infos[0] },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = descriptor_set, .dstBinding = 1, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &buffer_infos[1] }
    };
    vkUpdateDescriptorSets(device, 2, writes, 0, NULL);

    VkImageCreateInfo image_info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                     .imageType = VK_IMAGE_TYPE_2D,
                                     .format = color_format,
                                     .extent = { 1, 1, 1 },
                                     .mipLevels = 1,
                                     .arrayLayers = 1,
                                     .samples = 1,
                                     .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
    VkImage image;
    CHECK(vkCreateImage(device, &image_info, NULL, &image));
    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(device, image, &requirements);
    VkMemoryAllocateInfo allocate_info = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size,
                                           .memoryTypeIndex = memory_type(requirements.memoryTypeBits, 0) };
    VkDeviceMemory image_memory;
    CHECK(vkAllocateMemory(device, &allocate_info, NULL, &image_memory));
    CHECK(vkBindImageMemory(device, image, image_memory, 0));
    VkImageViewCreateInfo view_info = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
                                        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = color_format,
                                        .subresourceRange = { 1, 0, 1, 0, 1 } };
    VkImageView image_view;
    CHECK(vkCreateImageView(device, &view_info, NULL, &image_view));
    Buf readback = buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT);

    VkCommandPoolCreateInfo command_pool_info = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandPool command_pool;
    CHECK(vkCreateCommandPool(device, &command_pool_info, NULL, &command_pool));
    VkCommandBufferAllocateInfo command_buffer_info = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                        .commandPool = command_pool, .commandBufferCount = 1 };
    VkCommandBuffer commands;
    CHECK(vkAllocateCommandBuffers(device, &command_buffer_info, &commands));
    VkCommandBufferBeginInfo begin_info = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    CHECK(vkBeginCommandBuffer(commands, &begin_info));
    VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                     .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                     .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                     .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                     .srcQueueFamilyIndex = ~0u,
                                     .dstQueueFamilyIndex = ~0u,
                                     .image = image,
                                     .subresourceRange = { 1, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                         0, NULL, 0, NULL, 1, &barrier);
    VkRenderingAttachmentInfo color_attachment = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                                   .imageView = image_view,
                                                   .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                                   .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                                   .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                                   .clearValue.color.float32 = { -7, -7, -7, -7 } };
    VkRenderingInfo rendering = { VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { 1, 1 } },
                                  .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &color_attachment };
    vkCmdBeginRendering(commands, &rendering);
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &descriptor_set, 0, NULL);
    VkDeviceSize zero = 0;
    vkCmdBindVertexBuffers(commands, 0, 1, &vertex_buffer.handle, &zero);
    vkCmdDraw(commands, 3, 1, 0, 0);
    vkCmdEndRendering(commands);
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         NULL, 0, NULL, 1, &barrier);
    VkBufferImageCopy region = { 0, 0, 0, { 1, 0, 0, 1 }, { 0, 0, 0 }, { 1, 1, 1 } };
    vkCmdCopyImageToBuffer(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.handle, 1, &region);
    CHECK(vkEndCommandBuffer(commands));
    VkSubmitInfo submit_info = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands };
    CHECK(vkQueueSubmit(queue, 1, &submit_info, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(queue));
    float *pixel = readback.mapped;
    printf("output: %g %g %g %g\n", pixel[0], pixel[1], pixel[2], pixel[3]);
    return 0;
}
