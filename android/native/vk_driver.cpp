// Custom Vulkan driver loader via libadrenotools (BSD-2-Clause).
// On Qualcomm Adreno 6xx (where proprietary Vulkan 1.1 drivers exhibit severe GMEM
// binning / depth / tile-duplication artifacts in DXVK 1.9 and lack BC1-3 compression),
// AC_VK_DRIVER=auto automatically loads the bundled open-source MIT Mesa Turnip driver
// (libvulkan_turnip.so) from the installed APK, falling back safely to the system Vulkan
// driver on Adreno 7xx/8xx and non-Qualcomm GPUs.
//
// GPU detection uses BOTH /sys/class/kgsl/kgsl-3d0/gpu_model AND a SELinux-safe system
// libvulkan.so vkGetPhysicalDeviceProperties probe so Auto-Turnip works reliably on
// Android 13/14+ OEM ROMs (Realme/ColorOS, OnePlus, Xiaomi, Samsung) that block kgsl sysfs.
#include <android/log.h>
#include <jni.h>
#include <dlfcn.h>
#include <unistd.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#ifdef AC_ADRENOTOOLS
#include <adrenotools/driver.h>
#include <vulkan/vulkan.h>
#endif

extern "C" void dxvkAndroidSetInstanceProcAddr(void* entry);

static char g_vk_summary[384] = "Vulkan driver: system (default)";
extern "C" const char* acGetVulkanDriverSummary(void) { return g_vk_summary; }

static void setSummary(const char* fmt, const char* a, const char* b = "", const char* c = "") {
    std::snprintf(g_vk_summary, sizeof(g_vk_summary), fmt, a ? a : "", b ? b : "", c ? c : "");
    __android_log_print(ANDROID_LOG_INFO, "AC2Recomp", "%s", g_vk_summary);
}

#ifdef AC_ADRENOTOOLS
static bool probeVulkanDriverHasAdapter(void* gipaRaw, std::string& name, std::string& detail) {
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(gipaRaw);
    auto fail = [&](const char* reason) { detail = reason; return false; };
    if (!gipa) return fail("missing vkGetInstanceProcAddr");
    auto createInst = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!createInst) return fail("missing vkCreateInstance");
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    VkResult result = createInst(&ici, nullptr, &inst);
    detail = "create=" + std::to_string(result);
    if (result != VK_SUCCESS) return false;
    if (!inst) return fail("create=0 null instance");
    auto enumDevs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(inst, "vkGetPhysicalDeviceProperties"));
    auto destroyInst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
    if (!destroyInst) return fail("create=0 missing vkDestroyInstance");
    bool ok = false;
    if (!enumDevs || !getProps) {
        detail += !enumDevs ? " missing vkEnumeratePhysicalDevices" : " missing vkGetPhysicalDeviceProperties";
    } else {
        uint32_t count = 0;
        result = enumDevs(inst, &count, nullptr);
        detail += " countResult=" + std::to_string(result);
        if (result == VK_SUCCESS) {
            detail += " count=" + std::to_string(count);
            if (count) {
                VkPhysicalDevice dev = VK_NULL_HANDLE;
                uint32_t one = 1;
                result = enumDevs(inst, &one, &dev);
                detail += " listResult=" + std::to_string(result);
                // A single slot can yield VK_INCOMPLETE with a valid first adapter.
                if (result == VK_SUCCESS || result == VK_INCOMPLETE) {
                    if (one == 1 && dev) {
                        VkPhysicalDeviceProperties props{};
                        getProps(dev, &props);
                        name = props.deviceName;
                        detail += " vendor=" + std::to_string(props.vendorID)
                            + " driver=" + std::to_string(props.driverVersion);
                        ok = true;
                    } else {
                        detail += " no valid handle";
                    }
                }
            }
        }
    }
    destroyInst(inst, nullptr);
    return ok;
}

static std::string readKgslModel() {
    FILE* fp = std::fopen("/sys/class/kgsl/kgsl-3d0/gpu_model", "r");
    if (!fp) return {};
    char buf[128]{};
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
    std::fclose(fp);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) --n;
    return std::string(buf, n);
}

// SELinux-safe fallback: query the system libvulkan.so physical device name + vendorID.
static std::string querySystemVulkanGpu(uint32_t* outVendorId) {
    if (outVendorId) *outVendorId = 0;
    void* sysVk = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!sysVk) return {};
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(sysVk, "vkGetInstanceProcAddr"));
    std::string name;
    if (gipa) {
        auto createInst = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
        if (createInst) {
            VkApplicationInfo app{};
            app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
            app.apiVersion = VK_API_VERSION_1_1;
            VkInstanceCreateInfo ici{};
            ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
            ici.pApplicationInfo = &app;
            VkInstance inst = VK_NULL_HANDLE;
            if (createInst(&ici, nullptr, &inst) == VK_SUCCESS && inst) {
                auto enumDevs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
                auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(inst, "vkGetPhysicalDeviceProperties"));
                auto destroyInst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
                uint32_t count = 1;
                VkPhysicalDevice dev = VK_NULL_HANDLE;
                if (enumDevs && getProps && enumDevs(inst, &count, &dev) == VK_SUCCESS && count > 0 && dev) {
                    VkPhysicalDeviceProperties props{};
                    getProps(dev, &props);
                    if (outVendorId) *outVendorId = props.vendorID;
                    name = props.deviceName;
                }
                if (destroyInst) destroyInst(inst, nullptr);
            }
        }
    }
    dlclose(sysVk);
    return name;
}

// Matches Qualcomm Adreno 6xx in both sysfs ("Adreno650", "Adreno618v1") and
// Vulkan deviceName ("Adreno (TM) 650", "Adreno (TM) 618"), excluding Adreno 7xx+.
static bool isTurnipAutoGpu(const std::string& raw, uint32_t vendorId) {
    if (vendorId != 0 && vendorId != 0x5143) return false; // 0x5143 = Qualcomm
    std::string lower;
    lower.reserve(raw.size());
    for (char c : raw) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    size_t pos = lower.find("adreno");
    if (pos == std::string::npos) return false;
    pos += 6;
    while (pos < lower.size() && !std::isdigit(static_cast<unsigned char>(lower[pos]))) ++pos;
    if (pos >= lower.size()) return false;
    char series = lower[pos];
    return series == '6';
}
#endif

extern "C" void acLoadCustomVulkanDriver(JNIEnv* env, const char* tempDir) {
#ifdef AC_ADRENOTOOLS
    Dl_info dli{};
    if (!dladdr(reinterpret_cast<const void*>(&acLoadCustomVulkanDriver), &dli) || !dli.dli_fname) return;
    std::string hooks(dli.dli_fname);
    auto slash = hooks.rfind('/');
    if (slash == std::string::npos) return;
    hooks.resize(slash + 1);

    std::string drvDir, drvLib, detectedGpu, customLabel;
    bool isCustom = false;
    const char* mode = std::getenv("AC_VK_DRIVER");
    if (!mode || !*mode) mode = "auto";
    const char* extDir = std::getenv("AC_VK_DRIVER_DIR");
    const char* extLib = std::getenv("AC_VK_DRIVER_LIB");
    const char* extName = std::getenv("AC_VK_DRIVER_NAME");

    if ((std::strcmp(mode, "custom") == 0) || (extDir && *extDir && extLib && *extLib && std::strcmp(mode, "system") != 0 && std::strcmp(mode, "turnip") != 0)) {
        if (!extDir || !*extDir || !extLib || !*extLib) {
            setSummary("Vulkan driver: System fallback (custom driver not configured)", "");
            setenv("AC_VSYNC", "1", 0);
            return;
        }
        isCustom = true;
        drvDir = extDir;
        drvLib = extLib;
        customLabel = (extName && *extName) ? extName : extLib;
        std::string fullPath = drvDir;
        if (!fullPath.empty() && fullPath.back() != '/') fullPath += '/';
        fullPath += drvLib;
        if (access(fullPath.c_str(), R_OK) != 0) {
            setSummary("Vulkan driver: System fallback (custom driver missing: '%s')", fullPath.c_str());
            setenv("AC_VSYNC", "1", 0);
            return;
        }
        detectedGpu = customLabel;
    } else if (std::strcmp(mode, "system") == 0) {
        setSummary("Vulkan driver: System (manually selected)", "");
        setenv("AC_VSYNC", "1", 0);
        return;
    } else {
        if (std::strcmp(mode, "turnip") == 0) {
            detectedGpu = "manual";
        } else {
            uint32_t vendorId = 0;
            detectedGpu = readKgslModel();
            if (detectedGpu.empty()) {
                detectedGpu = querySystemVulkanGpu(&vendorId);
            }
            if (!isTurnipAutoGpu(detectedGpu, vendorId)) {
                setSummary("Vulkan driver: System (auto, gpu='%s')", detectedGpu.c_str());
                setenv("AC_VSYNC", "1", 0);
                return;
            }
            __android_log_print(ANDROID_LOG_INFO, "AC2Recomp",
                "Vulkan driver: auto-selecting bundled Mesa Turnip for '%s'", detectedGpu.c_str());
        }
        drvLib = "libvulkan_turnip.so";
        drvDir = hooks;
        if (hooks.find("!/") != std::string::npos) {
            drvDir.clear();
            jclass cls = env->FindClass("ch/plum/ac2recomp/BundledTurnip");
            auto prepare = cls ? env->GetStaticMethodID(cls, "prepare",
                "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;") : nullptr;
            auto path = prepare ? env->NewStringUTF(hooks.c_str()) : nullptr;
            auto cache = path && tempDir ? env->NewStringUTF(tempDir) : nullptr;
            auto dir = cache ? static_cast<jstring>(env->CallStaticObjectMethod(cls, prepare, path, cache)) : nullptr;
            if (dir && !env->ExceptionCheck()) {
                if (const char* value = env->GetStringUTFChars(dir, nullptr)) {
                    drvDir = value;
                    env->ReleaseStringUTFChars(dir, value);
                }
            }
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
        if (drvDir.empty() || access((drvDir + "/" + drvLib).c_str(), R_OK) != 0) {
            setSummary("Vulkan driver: System (bundled Turnip unavailable, gpu='%s')", detectedGpu.c_str());
            setenv("AC_VSYNC", "1", 0);
            return;
        }
    }

    if (!drvDir.empty() && drvDir.back() != '/') drvDir += '/';
    std::string fullPath = drvDir + drvLib;
    void* h = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM,
        tempDir && *tempDir ? tempDir : nullptr, hooks.c_str(), drvDir.c_str(), drvLib.c_str(), nullptr, nullptr);
    if (!h && isCustom) {
        // Fallback to direct dlopen for non-Adrenotools/standard ICD .so drivers.
        h = dlopen(fullPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    }
    if (h) {
        void* fn = dlsym(h, "vkGetInstanceProcAddr");
        std::string vkName, detail;
        bool usable = probeVulkanDriverHasAdapter(fn, vkName, detail);
        __android_log_print(ANDROID_LOG_INFO, "AC2Recomp", "Vulkan probe %s: %s adapter='%s'",
            isCustom ? "custom" : "bundled", detail.c_str(), vkName.c_str());
        if (usable) {
            dxvkAndroidSetInstanceProcAddr(fn);
            // Mesa Turnip presents cleanly via MAILBOX without the stock Qualcomm Adreno 830
            // checkerboard bug, avoiding FIFO half-rate quantization (20/30 fps drops).
            setenv("AC_VSYNC", "0", 0);
            if (isCustom) {
                setSummary("Vulkan driver: Custom ('%s', vk='%s', path='%s')",
                    customLabel.c_str(), vkName.empty() ? drvLib.c_str() : vkName.c_str(), fullPath.c_str());
            } else {
                setSummary("Vulkan driver: Bundled Turnip ('%s', detected='%s')",
                    vkName.empty() ? drvLib.c_str() : vkName.c_str(), detectedGpu.c_str());
            }
        } else {
            dlclose(h);
            setenv("AC_VSYNC", "1", 0);
            setSummary("Vulkan driver: System fallback (%s %s, path='%s')",
                isCustom ? customLabel.c_str() : "Turnip", detail.c_str(), fullPath.c_str());
        }
    } else {
        setenv("AC_VSYNC", "1", 0);
        setSummary("Vulkan driver: System fallback (%s load failed, path='%s')",
            isCustom ? customLabel.c_str() : "Turnip", fullPath.c_str());
    }
#else
    (void)env; (void)tempDir;
#endif
}
