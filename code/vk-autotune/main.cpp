/* SPDX-License-Identifier: MIT
 * vk_autotune v2 — VideoCore VII (V3D 7.1) LLM kernel harness runner
 */

#include <vulkan/vulkan.h>
#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifndef VK_AT_COMPILE_TOOL
#define VK_AT_COMPILE_TOOL "external"
#endif

static constexpr uint32_t BROADCOM_VENDOR_ID = 0x14E4u; // 5348

#define VK_CHECK(x)                                                             \
    do {                                                                        \
        VkResult err__ = (x);                                                   \
        if (err__ != VK_SUCCESS) {                                              \
            fprintf(stderr, "Vulkan error %d at %s:%d\n",                       \
                    (int)err__, __FILE__, __LINE__);                            \
            std::exit(1);                                                       \
        }                                                                       \
    } while (0)

static uint32_t ceil_div(uint32_t a, uint32_t b) { return (a + b - 1u) / b; }

static bool contains_str(const char* s, const char* needle) {
    return s && needle && std::strstr(s, needle) != nullptr;
}

static std::vector<uint32_t> load_spirv(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        fprintf(stderr, "ERROR: cannot open SPIR-V file '%s'\n", path.c_str());
        std::exit(1);
    }
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0 || (sz % 4) != 0) {
        fprintf(stderr, "ERROR: invalid SPIR-V size (%ld bytes) in '%s'\n", sz, path.c_str());
        std::fclose(f);
        std::exit(1);
    }
    std::vector<uint32_t> buf((size_t)sz / 4);
    if (std::fread(buf.data(), 1, (size_t)sz, f) != (size_t)sz) {
        fprintf(stderr, "ERROR: short read on '%s'\n", path.c_str());
        std::fclose(f);
        std::exit(1);
    }
    std::fclose(f);
    return buf;
}

// Deterministic xorshift32 PRNG producing floats in [-1.0, 1.0]
struct Rng {
    uint32_t s;
    explicit Rng(uint32_t seed) : s(seed ? seed : 0x9E3779B9u) {}
    uint32_t next_u32() {
        uint32_t x = s;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return s = x;
    }
    float next_f32() {
        // [-1, 1] using 24-bit mantissa precision
        return ((float)(next_u32() >> 8) * (1.0f / 8388608.0f)) - 1.0f;
    }
};

struct VulkanCtx {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice pdev = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t qfam = 0;
    VkQueue queue = VK_NULL_HANDLE;

    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceSubgroupProperties subprops{};
    bool has_exec_props = false;

    PFN_vkGetPipelineExecutablePropertiesKHR pfnGetExecProps = nullptr;
    PFN_vkGetPipelineExecutableStatisticsKHR pfnGetExecStats = nullptr;
    PFN_vkGetPipelineExecutableInternalRepresentationsKHR pfnGetExecIR = nullptr;

    VkCommandPool cpool = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout ppl = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkQueryPool qpool = VK_NULL_HANDLE;

    VkBuffer bufA = VK_NULL_HANDLE, bufB = VK_NULL_HANDLE, bufC = VK_NULL_HANDLE;
    VkDeviceMemory memA = VK_NULL_HANDLE, memB = VK_NULL_HANDLE, memC = VK_NULL_HANDLE;
    double timestamp_period_ns = 1.0;
};

static bool has_device_ext(VkPhysicalDevice pdev, const char* name) {
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(pdev, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    vkEnumerateDeviceExtensionProperties(pdev, nullptr, &n, exts.data());
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

static void create_buffer(VulkanCtx& C, VkDeviceSize size, VkBufferUsageFlags usage,
                          VkBuffer& buf, VkDeviceMemory& mem) {
    if (size > C.props.limits.maxStorageBufferRange) {
        fprintf(stderr, "ERROR: buffer size %llu exceeds maxStorageBufferRange (%u)\n",
                (unsigned long long)size, C.props.limits.maxStorageBufferRange);
        std::exit(1);
    }

    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_CHECK(vkCreateBuffer(C.device, &bi, nullptr, &buf));

    VkMemoryRequirements mr{};
    vkGetBufferMemoryRequirements(C.device, buf, &mr);

    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(C.pdev, &mp);
    const VkMemoryPropertyFlags want =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    uint32_t idx = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((mr.memoryTypeBits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & want) == want) {
            idx = i;
            break;
        }
    }
    if (idx == UINT32_MAX) {
        fprintf(stderr, "ERROR: no HOST_VISIBLE|HOST_COHERENT memory type found\n");
        std::exit(1);
    }

    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = idx;
    VK_CHECK(vkAllocateMemory(C.device, &ai, nullptr, &mem));
    VK_CHECK(vkBindBufferMemory(C.device, buf, mem, 0));
}

static void init_vulkan(VulkanCtx& C) {
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = "vk-autotune-v2";
    ai.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &ai;
    VK_CHECK(vkCreateInstance(&ici, nullptr, &C.instance));

    uint32_t ndev = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(C.instance, &ndev, nullptr));
    if (ndev == 0) {
        fprintf(stderr, "FATAL: no Vulkan physical devices found\n");
        std::exit(2);
    }
    std::vector<VkPhysicalDevice> devs(ndev);
    VK_CHECK(vkEnumeratePhysicalDevices(C.instance, &ndev, devs.data()));

    // Hard assertion: MUST select Broadcom VideoCore (vendorID == 0x14E4), never llvmpipe/CPU
    for (auto d : devs) {
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(d, &p);

        if (p.vendorID != BROADCOM_VENDOR_ID) continue;
        if (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) continue;
        if (contains_str(p.deviceName, "llvmpipe") ||
            contains_str(p.deviceName, "lavapipe") ||
            contains_str(p.deviceName, "software")) {
            continue;
        }

        uint32_t qf = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(d, &qf, nullptr);
        std::vector<VkQueueFamilyProperties> qfp(qf);
        vkGetPhysicalDeviceQueueFamilyProperties(d, &qf, qfp.data());
        for (uint32_t i = 0; i < qf; ++i) {
            if (qfp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                C.pdev = d;
                C.qfam = i;
                C.props = p;
                break;
            }
        }
        if (C.pdev) break;
    }

    if (!C.pdev) {
        fprintf(stderr,
                "FATAL: Broadcom VideoCore GPU (vendorID=0x%04X) not found. Refusing to fall back.\n"
                "Enumerated Vulkan devices:\n",
                BROADCOM_VENDOR_ID);
        for (auto d : devs) {
            VkPhysicalDeviceProperties p{};
            vkGetPhysicalDeviceProperties(d, &p);
            fprintf(stderr, "  - %s (vendorID=0x%04X, type=%d)\n",
                    p.deviceName, p.vendorID, (int)p.deviceType);
        }
        std::exit(2);
    }

    // Query subgroup properties
    C.subprops = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    p2.pNext = &C.subprops;
    vkGetPhysicalDeviceProperties2(C.pdev, &p2);

    // Query supported compute/storage/subgroup features without turning on robustBufferAccess
    C.has_exec_props = has_device_ext(C.pdev, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);

    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR sup_exec{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
    VkPhysicalDeviceVulkan13Features sup13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features sup12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan11Features sup11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceFeatures2 sup2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};

    sup2.pNext = &sup11;
    sup11.pNext = &sup12;
    sup12.pNext = &sup13;
    sup13.pNext = C.has_exec_props ? &sup_exec : nullptr;
    vkGetPhysicalDeviceFeatures2(C.pdev, &sup2);

    // Selectively enable useful compute features supported by either Mesa 25.x or 26.2+
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR en_exec{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
    VkPhysicalDeviceVulkan13Features en13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features en12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan11Features en11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceFeatures2 en2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};

    en2.features.shaderInt16 = sup2.features.shaderInt16;

    en11.storageBuffer16BitAccess            = sup11.storageBuffer16BitAccess;
    en11.uniformAndStorageBuffer16BitAccess  = sup11.uniformAndStorageBuffer16BitAccess;
    en11.storagePushConstant16               = sup11.storagePushConstant16;
    en11.variablePointersStorageBuffer       = sup11.variablePointersStorageBuffer;

    en12.storageBuffer8BitAccess             = sup12.storageBuffer8BitAccess;
    en12.uniformAndStorageBuffer8BitAccess   = sup12.uniformAndStorageBuffer8BitAccess;
    en12.storagePushConstant8                = sup12.storagePushConstant8;
    en12.shaderFloat16                       = sup12.shaderFloat16;
    en12.shaderInt8                          = sup12.shaderInt8;
    en12.scalarBlockLayout                   = sup12.scalarBlockLayout;
    en12.uniformBufferStandardLayout         = sup12.uniformBufferStandardLayout;
    en12.shaderSubgroupExtendedTypes         = sup12.shaderSubgroupExtendedTypes;
    en12.bufferDeviceAddress                 = sup12.bufferDeviceAddress;
    en12.vulkanMemoryModel                   = sup12.vulkanMemoryModel;
    en12.vulkanMemoryModelDeviceScope        = sup12.vulkanMemoryModelDeviceScope;
    en12.subgroupBroadcastDynamicId          = sup12.subgroupBroadcastDynamicId;

    en13.subgroupSizeControl                 = sup13.subgroupSizeControl;
    en13.computeFullSubgroups                = sup13.computeFullSubgroups;
    en13.synchronization2                    = sup13.synchronization2;
    en13.shaderZeroInitializeWorkgroupMemory = sup13.shaderZeroInitializeWorkgroupMemory;
    en13.shaderIntegerDotProduct             = sup13.shaderIntegerDotProduct;
    en13.maintenance4                        = sup13.maintenance4;

    std::vector<const char*> dev_exts;
    if (C.has_exec_props && sup_exec.pipelineExecutableInfo) {
        en_exec.pipelineExecutableInfo = VK_TRUE;
        dev_exts.push_back(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
    } else {
        C.has_exec_props = false;
    }

    en2.pNext = &en11;
    en11.pNext = &en12;
    en12.pNext = &en13;
    en13.pNext = C.has_exec_props ? &en_exec : nullptr;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = C.qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &en2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = (uint32_t)dev_exts.size();
    dci.ppEnabledExtensionNames = dev_exts.empty() ? nullptr : dev_exts.data();
    VK_CHECK(vkCreateDevice(C.pdev, &dci, nullptr, &C.device));
    vkGetDeviceQueue(C.device, C.qfam, 0, &C.queue);

    if (C.has_exec_props) {
        C.pfnGetExecProps = (PFN_vkGetPipelineExecutablePropertiesKHR)
            vkGetDeviceProcAddr(C.device, "vkGetPipelineExecutablePropertiesKHR");
        C.pfnGetExecStats = (PFN_vkGetPipelineExecutableStatisticsKHR)
            vkGetDeviceProcAddr(C.device, "vkGetPipelineExecutableStatisticsKHR");
        C.pfnGetExecIR = (PFN_vkGetPipelineExecutableInternalRepresentationsKHR)
            vkGetDeviceProcAddr(C.device, "vkGetPipelineExecutableInternalRepresentationsKHR");
        if (!C.pfnGetExecProps || !C.pfnGetExecStats) C.has_exec_props = false;
    }

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = C.qfam;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VK_CHECK(vkCreateCommandPool(C.device, &pci, nullptr, &C.cpool));

    // Descriptor set layout: binding 0 = A, binding 1 = B, binding 2 = C/D
    VkDescriptorSetLayoutBinding b[3] = {};
    for (uint32_t i = 0; i < 3; ++i) {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci.bindingCount = 3;
    dlci.pBindings = b;
    VK_CHECK(vkCreateDescriptorSetLayout(C.device, &dlci, nullptr, &C.dsl));

    // Push constants: { M, N, K, lda, ldb, ldc }
    VkPushConstantRange pcr{};
    pcr.offset = 0;
    pcr.size = 6 * sizeof(uint32_t);
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &C.dsl;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    VK_CHECK(vkCreatePipelineLayout(C.device, &plci, nullptr, &C.ppl));

    VkDescriptorPoolSize dps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &dps;
    VK_CHECK(vkCreateDescriptorPool(C.device, &dpci, nullptr, &C.dpool));

    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpci.queryCount = 2;
    VK_CHECK(vkCreateQueryPool(C.device, &qpci, nullptr, &C.qpool));

    C.timestamp_period_ns = C.props.limits.timestampPeriod ? C.props.limits.timestampPeriod : 1.0;

    fprintf(stderr,
        "# Device: %s (vendor=0x%04X, API %u.%u, driver=%u)\n"
        "# maxWGInv=%u  maxSMEM=%uB  subgroup=%u  fp16=%u  int8=%u  dot=%u  execProps=%u\n"
        "# compiler=%s\n",
        C.props.deviceName, C.props.vendorID,
        VK_VERSION_MAJOR(C.props.apiVersion), VK_VERSION_MINOR(C.props.apiVersion),
        C.props.driverVersion,
        C.props.limits.maxComputeWorkGroupInvocations,
        C.props.limits.maxComputeSharedMemorySize,
        C.subprops.subgroupSize,
        (unsigned)en12.shaderFloat16,
        (unsigned)en12.shaderInt8,
        (unsigned)en13.shaderIntegerDotProduct,
        (unsigned)C.has_exec_props,
        VK_AT_COMPILE_TOOL);
}

static std::string query_exec_stats(const VulkanCtx& C, VkPipeline pipe, bool dump_ir) {
    if (!C.has_exec_props) return "exec_props=unavailable";

    VkPipelineInfoKHR pinfo{VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR};
    pinfo.pipeline = pipe;

    uint32_t exec_cnt = 0;
    if (C.pfnGetExecProps(C.device, &pinfo, &exec_cnt, nullptr) != VK_SUCCESS || exec_cnt == 0) {
        return "exec_props=none";
    }
    std::vector<VkPipelineExecutablePropertiesKHR> eprops(
        exec_cnt, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR});
    C.pfnGetExecProps(C.device, &pinfo, &exec_cnt, eprops.data());

    std::ostringstream oss;
    for (uint32_t e = 0; e < exec_cnt; ++e) {
        VkPipelineExecutableInfoKHR einfo{VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR};
        einfo.pipeline = pipe;
        einfo.executableIndex = e;

        uint32_t stat_cnt = 0;
        C.pfnGetExecStats(C.device, &einfo, &stat_cnt, nullptr);
        std::vector<VkPipelineExecutableStatisticKHR> stats(
            stat_cnt, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR});
        C.pfnGetExecStats(C.device, &einfo, &stat_cnt, stats.data());

        if (e > 0) oss << " | ";
        oss << "sg=" << eprops[e].subgroupSize;
        for (const auto& s : stats) {
            // Normalize stat name for clean single-token parsing (no commas)
            std::string key = s.name;
            for (char& ch : key) {
                if (ch == ' ' || ch == ',') ch = '_';
            }
            oss << ";" << key << "=";
            switch (s.format) {
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR:
                    oss << (s.value.b32 ? 1 : 0);
                    break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR:
                    oss << (long long)s.value.i64;
                    break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR:
                    oss << (unsigned long long)s.value.u64;
                    break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR:
                    oss << s.value.f64;
                    break;
                default:
                    oss << "?";
                    break;
            }
        }

        if (dump_ir && C.pfnGetExecIR) {
            uint32_t ir_cnt = 0;
            C.pfnGetExecIR(C.device, &einfo, &ir_cnt, nullptr);
            std::vector<VkPipelineExecutableInternalRepresentationKHR> irs(
                ir_cnt, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INTERNAL_REPRESENTATION_KHR});
            C.pfnGetExecIR(C.device, &einfo, &ir_cnt, irs.data());
            for (auto& ir : irs) {
                if (!ir.isText || ir.dataSize == 0) continue;
                std::vector<char> txt(ir.dataSize + 1, 0);
                ir.pData = txt.data();
                C.pfnGetExecIR(C.device, &einfo, &ir_cnt, irs.data());
                fprintf(stderr, "--- IR [%s] ---\n%s\n", ir.name, txt.data());
            }
        }
    }
    return oss.str();
}

static void cmd_compute_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cb,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
}

static void cmd_host_read_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cb,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
}

enum class Mode { GEMM, GEMV };
enum class GemvMap { SUBGROUP, THREAD };

struct Cand {
    uint32_t TM = 0, TN = 0, TK = 0;
    uint32_t lszx = 0, lszy = 1;
    uint32_t smem = 0;
    uint32_t rpsg = 1; // GEMV: rows per subgroup (or rows per thread)
    bool use_spec = true;
};

struct RunCfg {
    Mode mode = Mode::GEMM;
    GemvMap gemv_map = GemvMap::SUBGROUP;
    std::string spv_path;
    uint32_t M = 0, N = 0, K = 0;
    uint32_t WARM = 5, REP = 30;
    uint64_t TIMEOUT_MS = 10000; // 10s default for fast hang recovery
    double SMEM_FRAC = 1.0;
    double TOL_ABS = 1e-3;
    double TOL_REL = 1e-3;
    uint32_t SEED = 1337;
    uint32_t override_gx = 0, override_gy = 0, override_gz = 1;
    uint32_t rows_per_wg = 0;
    bool no_spec = false;
    bool dump_ir = false;
    const char* CSV = nullptr;
};

static std::vector<std::pair<uint32_t, uint32_t>> parse_lsz(const char* s) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    if (!s || !*s) return out;
    uint32_t a = 0, b = 0;
    bool ia = false, ib = false, ix = false;
    for (const char* p = s;; ++p) {
        char c = *p;
        if (c >= '0' && c <= '9') {
            (ix ? b : a) = (ix ? b : a) * 10u + (uint32_t)(c - '0');
            (ix ? ib : ia) = true;
        } else if (c == 'x' || c == 'X') {
            ix = true;
        } else {
            if (ia && ib) out.emplace_back(a, b);
            a = b = 0;
            ia = ib = ix = false;
            if (!c) break;
        }
    }
    return out;
}

static std::vector<uint32_t> parse_u32_list(const char* s, const std::vector<uint32_t>& def) {
    if (!s || !*s) return def;
    std::vector<uint32_t> out;
    uint64_t v = 0;
    bool in = false;
    for (const char* p = s;; ++p) {
        char c = *p;
        if (c >= '0' && c <= '9') {
            v = v * 10u + (uint64_t)(c - '0');
            in = true;
        } else {
            if (in) { out.push_back((uint32_t)v); v = 0; in = false; }
            if (!c) break;
        }
    }
    return out.empty() ? def : out;
}

static void add_gemm_tile(std::vector<Cand>& G, uint32_t TM, uint32_t TN, uint32_t TK,
                          const std::vector<std::pair<uint32_t, uint32_t>>& LSZ, bool smem,
                          uint32_t maxWGInv, uint32_t maxSMEM,
                          uint32_t maxWGX, uint32_t maxWGY, int max_rn, int max_rm) {
    for (auto [x, y] : LSZ) {
        if (x * y > maxWGInv || x > maxWGX || y > maxWGY) continue;
        if (max_rn > 0 && (int)ceil_div(TN, x) > max_rn) continue;
        if (max_rm > 0 && (int)ceil_div(TM, y) > max_rm) continue;
        if (smem && 4ull * TK * (TM + TN) > maxSMEM) continue;
        Cand c{};
        c.TM = TM; c.TN = TN; c.TK = TK;
        c.lszx = x; c.lszy = y;
        c.smem = smem ? 1u : 0u;
        c.use_spec = true;
        G.push_back(c);
    }
}

static std::vector<Cand> build_candidates(const RunCfg& cfg,
                                          const VkPhysicalDeviceProperties& props,
                                          uint32_t subgroup, int argc, char** argv) {
    std::vector<Cand> grid;

    if (cfg.no_spec) {
        Cand c{};
        c.TM = 32; c.TN = 32; c.TK = subgroup;
        c.lszx = subgroup * 8; c.lszy = 1;
        c.rpsg = 1;
        c.use_spec = false;
        grid.push_back(c);
        return grid;
    }

    const uint32_t maxWGInv = props.limits.maxComputeWorkGroupInvocations;
    const uint32_t maxSMEM  = props.limits.maxComputeSharedMemorySize;
    const uint32_t maxWGX   = props.limits.maxComputeWorkGroupSize[0];
    const uint32_t maxWGY   = props.limits.maxComputeWorkGroupSize[1];

    if (cfg.mode == Mode::GEMV) {
        std::vector<uint32_t> lsxs  = {64, 128, 256};
        std::vector<uint32_t> rpsgs = {1, 2, 4};
        if (const char* e = getenv("AT_LSX"))  lsxs  = parse_u32_list(e, lsxs);
        if (const char* e = getenv("AT_RPSG")) rpsgs = parse_u32_list(e, rpsgs);
        for (int i = 1; i < argc; ++i) {
            if (!std::strncmp(argv[i], "--lsx=", 6))  lsxs  = parse_u32_list(argv[i] + 6, lsxs);
            if (!std::strncmp(argv[i], "--rpsg=", 7)) rpsgs = parse_u32_list(argv[i] + 7, rpsgs);
        }
        for (uint32_t lx : lsxs) {
            if (lx == 0 || lx > maxWGInv || lx > maxWGX) continue;
            if (cfg.gemv_map == GemvMap::SUBGROUP && (lx % subgroup) != 0) continue;
            for (uint32_t r : rpsgs) {
                if (r == 0) continue;
                Cand c{};
                c.lszx = lx; c.lszy = 1; c.rpsg = r; c.use_spec = true;
                grid.push_back(c);
            }
        }
        fprintf(stderr, "# Mode=GEMV  map=%s  candidates=%zu\n",
                cfg.gemv_map == GemvMap::SUBGROUP ? "sg" : "thread", grid.size());
        return grid;
    }

    // GEMM grid (v1 preset compatibility)
    std::string preset = "classic";
    std::vector<std::pair<uint32_t, uint32_t>> LSZ;
    std::vector<uint32_t> Ms = {32, 64, 80, 96};
    std::vector<uint32_t> Ns = {32, 48, 64};
    bool enable_smem = true, enable_nosmem = false;
    int max_rn = 4, max_rm = 4; // tighter default for V3D register budget
    std::vector<std::pair<uint32_t, uint32_t>> add_pairs;

    if (const char* e = getenv("AT_PRESET")) preset = e;
    if (const char* e = getenv("AT_LSZ")) LSZ = parse_lsz(e);
    if (const char* e = getenv("AT_MS")) Ms = parse_u32_list(e, Ms);
    if (const char* e = getenv("AT_NS")) Ns = parse_u32_list(e, Ns);
    if (const char* e = getenv("AT_ENABLE_SMEM")) enable_smem = std::atoi(e) != 0;
    if (const char* e = getenv("AT_ENABLE_NOSMEM")) enable_nosmem = std::atoi(e) != 0;
    if (const char* e = getenv("AT_MAX_RN")) max_rn = std::atoi(e);
    if (const char* e = getenv("AT_MAX_RM")) max_rm = std::atoi(e);

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (!std::strncmp(a, "--preset=", 9)) preset = a + 9;
        else if (!std::strncmp(a, "--lsz=", 6)) LSZ = parse_lsz(a + 6);
        else if (!std::strncmp(a, "--Ms=", 5)) Ms = parse_u32_list(a + 5, Ms);
        else if (!std::strncmp(a, "--Ns=", 5)) Ns = parse_u32_list(a + 5, Ns);
        else if (!std::strncmp(a, "--enable-smem=", 14)) enable_smem = std::atoi(a + 14) != 0;
        else if (!std::strncmp(a, "--enable-nosmem=", 16)) enable_nosmem = std::atoi(a + 16) != 0;
        else if (!std::strncmp(a, "--max-rn=", 9)) max_rn = std::atoi(a + 9);
        else if (!std::strncmp(a, "--max-rm=", 9)) max_rm = std::atoi(a + 9);
        else if (!std::strncmp(a, "--add-tiles=", 12)) add_pairs = parse_lsz(a + 12);
    }

    if (LSZ.empty()) {
        if (preset == "extended16k_capped") LSZ = {{16, 8}, {16, 16}};
        else if (preset == "classic")       LSZ = {{16, 8}, {16, 16}, {16, 4}};
        else                                LSZ = {{16, 8}, {16, 4}, {16, 1}};
    }

    const uint32_t TK = subgroup;
    if (enable_smem) {
        for (uint32_t TM : Ms)
            for (uint32_t TN : Ns)
                add_gemm_tile(grid, TM, TN, TK, LSZ, true, maxWGInv, maxSMEM, maxWGX, maxWGY, max_rn, max_rm);
    }
    if (enable_nosmem) {
        add_gemm_tile(grid, 32, 32, TK, LSZ, false, maxWGInv, maxSMEM, maxWGX, maxWGY, max_rn, max_rm);
    }
    for (auto [TM, TN] : add_pairs) {
        add_gemm_tile(grid, TM, TN, TK, LSZ, true, maxWGInv, maxSMEM, maxWGX, maxWGY, max_rn, max_rm);
    }

    std::sort(grid.begin(), grid.end(), [](const Cand& a, const Cand& b) {
        if (a.smem != b.smem) return a.smem > b.smem;
        if (a.TM != b.TM) return a.TM < b.TM;
        if (a.TN != b.TN) return a.TN < b.TN;
        if (a.lszx != b.lszx) return a.lszx < b.lszx;
        return a.lszy < b.lszy;
    });
    grid.erase(std::unique(grid.begin(), grid.end(), [](const Cand& a, const Cand& b) {
        return a.TM == b.TM && a.TN == b.TN && a.TK == b.TK &&
               a.lszx == b.lszx && a.lszy == b.lszy && a.smem == b.smem;
    }), grid.end());

    fprintf(stderr, "# Mode=GEMM  preset=%s  candidates=%zu\n", preset.c_str(), grid.size());
    return grid;
}

static RunCfg parse_runcfg(int argc, char** argv) {
    RunCfg r;
    if (const char* s = getenv("AT_MODE")) {
        if (std::strcmp(s, "gemv") == 0) r.mode = Mode::GEMV;
    }
    if (const char* s = getenv("AT_SPV")) r.spv_path = s;
    if (const char* s = getenv("AT_M")) r.M = (uint32_t)std::atoi(s);
    if (const char* s = getenv("AT_N")) r.N = (uint32_t)std::atoi(s);
    if (const char* s = getenv("AT_K")) r.K = (uint32_t)std::atoi(s);
    if (const char* s = getenv("AT_WARM")) r.WARM = (uint32_t)std::atoi(s);
    if (const char* s = getenv("AT_REP")) r.REP = (uint32_t)std::atoi(s);
    if (const char* s = getenv("AT_TIMEOUT_MS")) r.TIMEOUT_MS = std::strtoull(s, nullptr, 10);
    if (const char* s = getenv("AT_CSV")) r.CSV = s;
    if (const char* s = getenv("AT_SMEM_FRAC")) r.SMEM_FRAC = std::clamp(std::atof(s), 0.5, 1.0);

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (!std::strcmp(a, "--mode=gemv")) r.mode = Mode::GEMV;
        else if (!std::strcmp(a, "--mode=gemm")) r.mode = Mode::GEMM;
        else if (!std::strncmp(a, "--spv=", 6)) r.spv_path = a + 6;
        else if (!std::strcmp(a, "--gemv-map=thread")) r.gemv_map = GemvMap::THREAD;
        else if (!std::strcmp(a, "--gemv-map=sg")) r.gemv_map = GemvMap::SUBGROUP;
        else if (!std::strncmp(a, "--M=", 4)) r.M = (uint32_t)std::atoi(a + 4);
        else if (!std::strncmp(a, "--N=", 4)) r.N = (uint32_t)std::atoi(a + 4);
        else if (!std::strncmp(a, "--K=", 4)) r.K = (uint32_t)std::atoi(a + 4);
        else if (!std::strncmp(a, "--warm=", 7)) r.WARM = (uint32_t)std::atoi(a + 7);
        else if (!std::strncmp(a, "--rep=", 6)) r.REP = (uint32_t)std::atoi(a + 6);
        else if (!std::strncmp(a, "--timeout-ms=", 13)) r.TIMEOUT_MS = std::strtoull(a + 13, nullptr, 10);
        else if (!std::strncmp(a, "--tol=", 6)) { r.TOL_ABS = r.TOL_REL = std::atof(a + 6); }
        else if (!std::strncmp(a, "--seed=", 7)) r.SEED = (uint32_t)std::strtoul(a + 7, nullptr, 10);
        else if (!std::strncmp(a, "--gx=", 5)) r.override_gx = (uint32_t)std::atoi(a + 5);
        else if (!std::strncmp(a, "--gy=", 5)) r.override_gy = (uint32_t)std::atoi(a + 5);
        else if (!std::strncmp(a, "--gz=", 5)) r.override_gz = (uint32_t)std::atoi(a + 5);
        else if (!std::strncmp(a, "--rows-per-wg=", 14)) r.rows_per_wg = (uint32_t)std::atoi(a + 14);
        else if (!std::strcmp(a, "--no-spec")) r.no_spec = true;
        else if (!std::strcmp(a, "--dump-ir")) r.dump_ir = true;
        else if (!std::strncmp(a, "--csv=", 6)) r.CSV = a + 6;
    }

    if (r.mode == Mode::GEMV) {
        if (r.M == 0) r.M = 4096;
        if (r.K == 0) r.K = 4096;
        r.N = 1;
        if (r.spv_path.empty()) r.spv_path = "shaders/gemv.spv";
    } else {
        if (r.M == 0) r.M = 1024;
        if (r.N == 0) r.N = 1024;
        if (r.K == 0) r.K = 1024;
        if (r.spv_path.empty()) r.spv_path = "shaders/gemm.spv";
    }
    return r;
}

// Precomputed CPU ground-truth samples (full for GEMV or small GEMM; strategic + random spot-checks for huge GEMM)
struct RefSample {
    uint32_t row, col;
    float expected;
};

static std::vector<RefSample> build_cpu_reference(const RunCfg& cfg, const float* A, const float* B) {
    std::vector<RefSample> refs;
    const uint64_t total_ops = (uint64_t)cfg.M * cfg.N * cfg.K;
    const bool full_check = (cfg.mode == Mode::GEMV) || (total_ops <= 256ull * 1000ull * 1000ull);

    auto compute_elem = [&](uint32_t r, uint32_t c) -> float {
        double acc = 0.0;
        const float* arow = A + (size_t)r * cfg.K;
        if (cfg.N == 1) {
            for (uint32_t k = 0; k < cfg.K; ++k) acc += (double)arow[k] * (double)B[k];
        } else {
            for (uint32_t k = 0; k < cfg.K; ++k) acc += (double)arow[k] * (double)B[(size_t)k * cfg.N + c];
        }
        return (float)acc;
    };

    if (full_check) {
        refs.reserve((size_t)cfg.M * cfg.N);
        for (uint32_t r = 0; r < cfg.M; ++r)
            for (uint32_t c = 0; c < cfg.N; ++c)
                refs.push_back({r, c, compute_elem(r, c)});
    } else {
        // Always check corners and unaligned tails + 1024 random interior points
        std::vector<std::pair<uint32_t, uint32_t>> pts = {
            {0, 0}, {0, cfg.N - 1}, {cfg.M - 1, 0}, {cfg.M - 1, cfg.N - 1},
            {cfg.M / 2, cfg.N / 2}, {cfg.M - 1, cfg.N > 2 ? cfg.N - 2 : 0}
        };
        Rng rng(cfg.SEED ^ 0xA5A55A5Au);
        for (uint32_t i = 0; i < 1024; ++i) {
            pts.emplace_back(rng.next_u32() % cfg.M, rng.next_u32() % cfg.N);
        }
        refs.reserve(pts.size());
        for (auto [r, c] : pts) refs.push_back({r, c, compute_elem(r, c)});
    }

    fprintf(stderr, "# CPU reference ready (%s: %zu checked elements)\n",
            full_check ? "full" : "sampled+nan-scan", refs.size());
    return refs;
}

struct VerifyResult {
    bool ok = true;
    double max_abs_err = 0.0;
    double max_rel_err = 0.0;
    uint32_t bad_count = 0;
    uint32_t nonfinite_count = 0;
    uint32_t first_r = 0, first_c = 0;
    float first_got = 0.0f, first_exp = 0.0f;
};

static VerifyResult verify_output(const RunCfg& cfg, const float* gotC,
                                  const std::vector<RefSample>& refs) {
    VerifyResult res{};
    const size_t total = (size_t)cfg.M * cfg.N;
    for (size_t i = 0; i < total; ++i) {
        if (!std::isfinite(gotC[i])) {
            if (res.nonfinite_count == 0 && res.bad_count == 0) {
                res.first_r = (uint32_t)(i / cfg.N);
                res.first_c = (uint32_t)(i % cfg.N);
                res.first_got = gotC[i];
                res.first_exp = 0.0f;
            }
            res.nonfinite_count++;
            res.ok = false;
        }
    }
    for (const auto& s : refs) {
        const float got = gotC[(size_t)s.row * cfg.N + s.col];
        if (!std::isfinite(got)) { res.ok = false; continue; }
        const double abs_err = std::fabs((double)got - (double)s.expected);
        const double rel_err = abs_err / std::max(1e-6, std::fabs((double)s.expected));
        if (abs_err > res.max_abs_err) res.max_abs_err = abs_err;
        if (rel_err > res.max_rel_err) res.max_rel_err = rel_err;
        if (abs_err > cfg.TOL_ABS + cfg.TOL_REL * std::fabs((double)s.expected)) {
            if (res.bad_count == 0 && res.nonfinite_count == 0) {
                res.first_r = s.row;
                res.first_c = s.col;
                res.first_got = got;
                res.first_exp = s.expected;
            }
            res.bad_count++;
            res.ok = false;
        }
    }
    return res;
}

static VkShaderModule make_shader(VkDevice dev, const std::vector<uint32_t>& spv) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = spv.size() * sizeof(uint32_t);
    ci.pCode = spv.data();
    VkShaderModule mod = VK_NULL_HANDLE;
    VK_CHECK(vkCreateShaderModule(dev, &ci, nullptr, &mod));
    return mod;
}

// Safe hang exit: NEVER destroy in-flight Vulkan objects; flush logs and _exit(124)
[[noreturn]] static void abort_on_timeout(FILE* csv, const char* phase, uint64_t timeout_ms) {
    fprintf(stdout, "  -> [TIMEOUT] in %s after %llu ms (exiting 124 without touching hung GPU queue)\n",
            phase, (unsigned long long)timeout_ms);
    std::fflush(stdout);
    std::fflush(stderr);
    if (csv) std::fflush(csv);
    _exit(124);
}

int main(int argc, char** argv) {
    VulkanCtx C;
    init_vulkan(C);
    RunCfg cfg = parse_runcfg(argc, argv);

    const size_t elemsA = (size_t)cfg.M * cfg.K;
    const size_t elemsB = (size_t)cfg.K * cfg.N;
    const size_t elemsC = (size_t)cfg.M * cfg.N;
    const VkDeviceSize sizeA = elemsA * sizeof(float);
    const VkDeviceSize sizeB = elemsB * sizeof(float);
    const VkDeviceSize sizeC = elemsC * sizeof(float);

    create_buffer(C, sizeA, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, C.bufA, C.memA);
    create_buffer(C, sizeB, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, C.bufB, C.memB);
    create_buffer(C, sizeC, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, C.bufC, C.memC);

    // Fill A, B with deterministic random data in [-1, 1] and compute CPU ground truth
    std::vector<float> hostA(elemsA), hostB(elemsB);
    {
        Rng rng(cfg.SEED);
        for (size_t i = 0; i < elemsA; ++i) hostA[i] = rng.next_f32();
        for (size_t i = 0; i < elemsB; ++i) hostB[i] = rng.next_f32();

        void* p = nullptr;
        VK_CHECK(vkMapMemory(C.device, C.memA, 0, VK_WHOLE_SIZE, 0, &p));
        std::memcpy(p, hostA.data(), (size_t)sizeA);
        vkUnmapMemory(C.device, C.memA);

        VK_CHECK(vkMapMemory(C.device, C.memB, 0, VK_WHOLE_SIZE, 0, &p));
        std::memcpy(p, hostB.data(), (size_t)sizeB);
        vkUnmapMemory(C.device, C.memB);
    }

    auto refs = build_cpu_reference(cfg, hostA.data(), hostB.data());
    hostA.clear(); hostA.shrink_to_fit();
    hostB.clear(); hostB.shrink_to_fit();

    // Keep bufC persistently mapped for fast NaN poisoning + verification
    float* mappedC = nullptr;
    VK_CHECK(vkMapMemory(C.device, C.memC, 0, VK_WHOLE_SIZE, 0, (void**)&mappedC));

    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = C.dpool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &C.dsl;
    VkDescriptorSet dset = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateDescriptorSets(C.device, &dsai, &dset));

    VkDescriptorBufferInfo biA{C.bufA, 0, sizeA}, biB{C.bufB, 0, sizeB}, biC{C.bufC, 0, sizeC};
    VkWriteDescriptorSet w[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = dset;
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    w[0].pBufferInfo = &biA;
    w[1].pBufferInfo = &biB;
    w[2].pBufferInfo = &biC;
    vkUpdateDescriptorSets(C.device, 3, w, 0, nullptr);

    fprintf(stderr, "# Loading SPIR-V: %s  shape=(%u, %u, %u)\n",
            cfg.spv_path.c_str(), cfg.M, cfg.N, cfg.K);
    auto spv = load_spirv(cfg.spv_path);
    VkShaderModule mod = make_shader(C.device, spv);

    auto grid = build_candidates(cfg, C.props, C.subprops.subgroupSize, argc, argv);

    FILE* csv = nullptr;
    if (cfg.CSV) {
        csv = std::fopen(cfg.CSV, "w");
        if (csv) {
            fprintf(csv, "mode,TM,TN,TK,lszx,lszy,smem,rpsg,M,N,K,status,"
                         "usec_per_iter,gflops,gb_per_s,max_abs_err,max_rel_err,qpu_stats\n");
        }
    }

    struct Push { uint32_t M, N, K, lda, ldb, ldc; };
    const Push push = {cfg.M, cfg.N, cfg.K, cfg.K, cfg.N, cfg.N};
    const char* mode_str = (cfg.mode == Mode::GEMV) ? "gemv" : "gemm";

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = C.cpool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateCommandBuffers(C.device, &cbai, &cb));

    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    VK_CHECK(vkCreateFence(C.device, &fci, nullptr, &fence));

    uint32_t idx = 0;
    for (const auto& g : grid) {
        idx++;
        if (cfg.mode == Mode::GEMV) {
            printf("[%u/%zu] GEMV lszx=%u rpsg=%u spec=%u ...\n",
                   idx, grid.size(), g.lszx, g.rpsg, (unsigned)g.use_spec);
        } else {
            printf("[%u/%zu] GEMM TM=%u TN=%u TK=%u lsz=(%u,%u) smem=%u spec=%u ...\n",
                   idx, grid.size(), g.TM, g.TN, g.TK, g.lszx, g.lszy, g.smem, (unsigned)g.use_spec);
        }
        std::fflush(stdout);

        // SMEM budget gate for GEMM spec sweep
        if (cfg.mode == Mode::GEMM && g.use_spec && g.smem) {
            uint32_t budget = (uint32_t)(C.props.limits.maxComputeSharedMemorySize * cfg.SMEM_FRAC);
            uint32_t needed = 4u * g.TK * (g.TM + g.TN);
            if (needed > budget) {
                printf("  -> [SKIP_SMEM] needs %uB > budget %uB\n", needed, budget);
                if (csv) {
                    fprintf(csv, "%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,SKIP_SMEM,0,0,0,0,0,\n",
                            mode_str, g.TM, g.TN, g.TK, g.lszx, g.lszy, g.smem, g.rpsg,
                            cfg.M, cfg.N, cfg.K);
                }
                continue;
            }
        }

        // Specialization constants (ignored if --no-spec)
        struct GemmSpec { uint32_t lsx, lsy, TM, TN, TK, USE_SMEM, SH_ELEMS; } gemm_spec{};
        struct GemvSpec { uint32_t lsx, rpsg; } gemv_spec{};
        VkSpecializationMapEntry me[7]{};
        VkSpecializationInfo si{};

        if (g.use_spec) {
            if (cfg.mode == Mode::GEMM) {
                gemm_spec = {g.lszx, g.lszy, g.TM, g.TN, g.TK, g.smem, g.TM * g.TK + g.TK * g.TN};
                for (uint32_t i = 0; i < 7; ++i) {
                    me[i] = {i, i * (uint32_t)sizeof(uint32_t), sizeof(uint32_t)};
                }
                si = {7, me, sizeof(gemm_spec), &gemm_spec};
            } else {
                gemv_spec = {g.lszx, g.rpsg};
                me[0] = {0, 0, sizeof(uint32_t)};
                me[1] = {1, (uint32_t)sizeof(uint32_t), sizeof(uint32_t)};
                si = {2, me, sizeof(gemv_spec), &gemv_spec};
            }
        }

        VkPipelineShaderStageCreateInfo ss{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ss.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ss.module = mod;
        ss.pName = "main";
        ss.pSpecializationInfo = g.use_spec ? &si : nullptr;

        VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pci.stage = ss;
        pci.layout = C.ppl;
        if (C.has_exec_props) {
            pci.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
            if (cfg.dump_ir) pci.flags |= VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR;
        }

        VkPipeline pipe = VK_NULL_HANDLE;
        VkResult perr = vkCreateComputePipelines(C.device, VK_NULL_HANDLE, 1, &pci, nullptr, &pipe);
        if (perr != VK_SUCCESS) {
            printf("  -> [COMPILE_FAIL] err=%d\n", (int)perr);
            if (csv) {
                fprintf(csv, "%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,COMPILE_FAIL,0,0,0,0,0,\n",
                        mode_str, g.TM, g.TN, g.TK, g.lszx, g.lszy, g.smem, g.rpsg,
                        cfg.M, cfg.N, cfg.K);
            }
            continue;
        }

        const std::string qpu_stats = query_exec_stats(C, pipe, cfg.dump_ir);

        // Compute dispatch grid
        uint32_t groupsX = 1, groupsY = 1, groupsZ = cfg.override_gz;
        if (cfg.mode == Mode::GEMV) {
            if (cfg.override_gx > 0) {
                groupsX = cfg.override_gx;
            } else if (cfg.rows_per_wg > 0) {
                groupsX = ceil_div(cfg.M, cfg.rows_per_wg);
            } else {
                uint32_t rpwg = (cfg.gemv_map == GemvMap::SUBGROUP)
                    ? (g.lszx / C.subprops.subgroupSize) * g.rpsg
                    : g.lszx * g.rpsg;
                groupsX = ceil_div(cfg.M, std::max(1u, rpwg));
            }
            groupsY = cfg.override_gy > 0 ? cfg.override_gy : 1u;
        } else {
            groupsX = cfg.override_gx > 0 ? cfg.override_gx : ceil_div(cfg.N, g.TN);
            groupsY = cfg.override_gy > 0 ? cfg.override_gy : ceil_div(cfg.M, g.TM);
        }

        // --- Phase 1: Single-dispatch verification (poison bufC with NaN first) ---
        std::fill_n(mappedC, elemsC, std::numeric_limits<float>::quiet_NaN());

        VK_CHECK(vkResetCommandBuffer(cb, 0));
        VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(cb, &cbi));
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, C.ppl, 0, 1, &dset, 0, nullptr);
        vkCmdPushConstants(cb, C.ppl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push), &push);
        vkCmdDispatch(cb, groupsX, groupsY, groupsZ);
        cmd_host_read_barrier(cb);
        VK_CHECK(vkEndCommandBuffer(cb));

        VK_CHECK(vkResetFences(C.device, 1, &fence));
        VkSubmitInfo sub{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        sub.commandBufferCount = 1;
        sub.pCommandBuffers = &cb;
        VK_CHECK(vkQueueSubmit(C.queue, 1, &sub, fence));

        VkResult wres = vkWaitForFences(C.device, 1, &fence, VK_TRUE, cfg.TIMEOUT_MS * 1000000ull);
        if (wres == VK_TIMEOUT) {
            if (csv) {
                fprintf(csv, "%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,TIMEOUT_VERIFY,0,0,0,0,0,%s\n",
                        mode_str, g.TM, g.TN, g.TK, g.lszx, g.lszy, g.smem, g.rpsg,
                        cfg.M, cfg.N, cfg.K, qpu_stats.c_str());
            }
            abort_on_timeout(csv, "verify", cfg.TIMEOUT_MS);
        } else if (wres != VK_SUCCESS) {
            printf("  -> [WAIT_FAIL] err=%d  stats=[%s]\n", (int)wres, qpu_stats.c_str());
            vkDestroyPipeline(C.device, pipe, nullptr);
            continue;
        }

        VerifyResult vr = verify_output(cfg, mappedC, refs);
        if (!vr.ok) {
            printf("  -> [VERIFY_FAIL] bad=%u nonfinite=%u max_abs=%.3e max_rel=%.3e "
                   "first@(%u,%u) got=%g exp=%g  stats=[%s]\n",
                   vr.bad_count, vr.nonfinite_count, vr.max_abs_err, vr.max_rel_err,
                   vr.first_r, vr.first_c, vr.first_got, vr.first_exp, qpu_stats.c_str());
            if (csv) {
                fprintf(csv, "%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,VERIFY_FAIL,0,0,0,%.6e,%.6e,%s\n",
                        mode_str, g.TM, g.TN, g.TK, g.lszx, g.lszy, g.smem, g.rpsg,
                        cfg.M, cfg.N, cfg.K, vr.max_abs_err, vr.max_rel_err, qpu_stats.c_str());
            }
            vkDestroyPipeline(C.device, pipe, nullptr);
            continue;
        }

        // --- Phase 2: Warmup + barriered timed dispatches ---
        VK_CHECK(vkResetCommandBuffer(cb, 0));
        VK_CHECK(vkBeginCommandBuffer(cb, &cbi));
        vkCmdResetQueryPool(cb, C.qpool, 0, 2);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, C.ppl, 0, 1, &dset, 0, nullptr);
        vkCmdPushConstants(cb, C.ppl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push), &push);

        for (uint32_t i = 0; i < cfg.WARM; ++i) {
            vkCmdDispatch(cb, groupsX, groupsY, groupsZ);
            cmd_compute_barrier(cb);
        }

        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, C.qpool, 0);
        for (uint32_t i = 0; i < cfg.REP; ++i) {
            vkCmdDispatch(cb, groupsX, groupsY, groupsZ);
            cmd_compute_barrier(cb);
        }
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, C.qpool, 1);
        VK_CHECK(vkEndCommandBuffer(cb));

        VK_CHECK(vkResetFences(C.device, 1, &fence));
        VK_CHECK(vkQueueSubmit(C.queue, 1, &sub, fence));

        wres = vkWaitForFences(C.device, 1, &fence, VK_TRUE, cfg.TIMEOUT_MS * 1000000ull);
        if (wres == VK_TIMEOUT) {
            if (csv) {
                fprintf(csv, "%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,TIMEOUT_BENCH,0,0,0,0,0,%s\n",
                        mode_str, g.TM, g.TN, g.TK, g.lszx, g.lszy, g.smem, g.rpsg,
                        cfg.M, cfg.N, cfg.K, qpu_stats.c_str());
            }
            abort_on_timeout(csv, "bench", cfg.TIMEOUT_MS);
        } else if (wres != VK_SUCCESS) {
            printf("  -> [WAIT_FAIL] err=%d  stats=[%s]\n", (int)wres, qpu_stats.c_str());
            vkDestroyPipeline(C.device, pipe, nullptr);
            continue;
        }

        uint64_t t[2] = {0, 0};
        VK_CHECK(vkGetQueryPoolResults(C.device, C.qpool, 0, 2, sizeof(t), t, sizeof(uint64_t),
                                       VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));

        const double elapsed_ns    = (double)(t[1] - t[0]) * C.timestamp_period_ns;
        const double usec_per_iter = (elapsed_ns / 1000.0) / (double)cfg.REP;
        const double flops         = 2.0 * (double)cfg.M * (double)cfg.N * (double)cfg.K;
        const double gflops        = flops / (usec_per_iter * 1e3);
        const double bytes         = (double)(sizeA + sizeB + sizeC);
        const double gb_per_s      = bytes / (usec_per_iter * 1e3);

        printf("  -> [OK] usec=%.3f  GFLOP/s=%.3f  GB/s=%.3f  max_err=%.2e  stats=[%s]\n",
               usec_per_iter, gflops, gb_per_s, vr.max_abs_err, qpu_stats.c_str());
        if (csv) {
            fprintf(csv, "%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,OK,%.6f,%.6f,%.6f,%.6e,%.6e,%s\n",
                    mode_str, g.TM, g.TN, g.TK, g.lszx, g.lszy, g.smem, g.rpsg,
                    cfg.M, cfg.N, cfg.K, usec_per_iter, gflops, gb_per_s,
                    vr.max_abs_err, vr.max_rel_err, qpu_stats.c_str());
            std::fflush(csv);
        }

        vkDestroyPipeline(C.device, pipe, nullptr);
    }

    if (csv) std::fclose(csv);

    vkDestroyFence(C.device, fence, nullptr);
    vkFreeCommandBuffers(C.device, C.cpool, 1, &cb);
    vkDestroyShaderModule(C.device, mod, nullptr);
    vkUnmapMemory(C.device, C.memC);
    vkDestroyBuffer(C.device, C.bufA, nullptr);
    vkDestroyBuffer(C.device, C.bufB, nullptr);
    vkDestroyBuffer(C.device, C.bufC, nullptr);
    vkFreeMemory(C.device, C.memA, nullptr);
    vkFreeMemory(C.device, C.memB, nullptr);
    vkFreeMemory(C.device, C.memC, nullptr);
    vkDestroyDescriptorPool(C.device, C.dpool, nullptr);
    vkDestroyPipelineLayout(C.device, C.ppl, nullptr);
    vkDestroyDescriptorSetLayout(C.device, C.dsl, nullptr);
    vkDestroyQueryPool(C.device, C.qpool, nullptr);
    vkDestroyCommandPool(C.device, C.cpool, nullptr);
    vkDestroyDevice(C.device, nullptr);
    vkDestroyInstance(C.instance, nullptr);
    return 0;
}
