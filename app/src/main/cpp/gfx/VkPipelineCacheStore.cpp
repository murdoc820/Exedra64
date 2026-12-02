#include "VkPipelineCacheStore.h"

#include <android/log.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../loader/FramePacing.h"

#define LOG_TAG "HyperPlay.VkPipeCache"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace hyperplay::gfx::pipecache {
namespace {

constexpr size_t kMaxFileBytes = 512u * 1024u * 1024u;
constexpr const char* kFileName = "vk_pipelines.bin";

struct Entry {
    VkPipelineCache cache = VK_NULL_HANDLE;
    PFN_vkGetPipelineCacheData getData = nullptr;
    PFN_vkDestroyPipelineCache destroy = nullptr;
};

std::mutex g_mutex;
std::string g_dir;
std::unordered_map<VkDevice, Entry> g_caches;
VkDevice g_lastDevice = VK_NULL_HANDLE;  // dispositivo usado más recientemente
bool g_saverStarted = false;
std::atomic<uint32_t> g_dirty{0};

void mkdirP(const std::string& path) {
    if (path.empty()) return;
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' || i + 1 == path.size()) {
            if (cur.size() > 1) ::mkdir(cur.c_str(), 0771);
        }
    }
}

std::vector<uint8_t> readFile(const std::string& path) {
    std::vector<uint8_t> out;
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return out;
    if (std::fseek(fp, 0, SEEK_END) == 0) {
        const long sz = std::ftell(fp);
        if (sz > 0 && static_cast<size_t>(sz) <= kMaxFileBytes && std::fseek(fp, 0, SEEK_SET) == 0) {
            out.resize(static_cast<size_t>(sz));
            if (std::fread(out.data(), 1, out.size(), fp) != out.size()) out.clear();
        }
    }
    std::fclose(fp);
    return out;
}

void saveOnce(uint32_t dirtyNow, uint32_t dirtyBefore) {
    Entry e;
    std::string dir;
    VkDevice dev = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_caches.find(g_lastDevice);
        if (it == g_caches.end() || g_dir.empty()) return;
        e = it->second;
        dev = it->first;
        dir = g_dir;
    }
    if (!e.getData || e.cache == VK_NULL_HANDLE) return;
    size_t size = 0;
    if (e.getData(dev, e.cache, &size, nullptr) != VK_SUCCESS || size == 0 || size > kMaxFileBytes) return;
    std::vector<uint8_t> data(size);
    const VkResult r = e.getData(dev, e.cache, &size, data.data());
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) return;
    data.resize(size);
    const std::string finalPath = dir + "/" + kFileName;
    const std::string tmpPath = finalPath + ".tmp";
    FILE* fp = std::fopen(tmpPath.c_str(), "wb");
    if (!fp) {
        LOGW("No se pudo escribir %s", tmpPath.c_str());
        return;
    }
    const bool ok = std::fwrite(data.data(), 1, data.size(), fp) == data.size();
    std::fclose(fp);
    if (!ok || std::rename(tmpPath.c_str(), finalPath.c_str()) != 0) {
        LOGW("No se pudo guardar la caché de pipelines en %s", finalPath.c_str());
        std::remove(tmpPath.c_str());
        return;
    }
    LOGI("Caché de pipelines Vulkan guardada: %zu bytes (+%u pipelines)", data.size(), dirtyNow - dirtyBefore);
}

void saverLoop() {
    using Clock = std::chrono::steady_clock;
    uint32_t lastSaved = 0;
    auto lastSaveTime = Clock::now();
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        const uint32_t d = g_dirty.load(std::memory_order_relaxed);
        if (d == lastSaved) continue;
        const bool elapsed = Clock::now() - lastSaveTime >= std::chrono::seconds(10);
        if (!elapsed && !::hyperplay::pacing::paused()) continue;
        saveOnce(d, lastSaved);
        lastSaved = d;
        lastSaveTime = Clock::now();
    }
}

}  // namespace

void setDirectory(const std::string& dir) {
    mkdirP(dir);
    std::lock_guard<std::mutex> lk(g_mutex);
    g_dir = dir;
}

VkPipelineCache get(VkDevice device, PFN_vkGetDeviceProcAddr gdpa) {
    if (device == VK_NULL_HANDLE || !gdpa) return VK_NULL_HANDLE;
    std::string dir;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_caches.find(device);
        if (it != g_caches.end()) {
            g_lastDevice = device;
            return it->second.cache;
        }
        dir = g_dir;
    }

    auto create = reinterpret_cast<PFN_vkCreatePipelineCache>(gdpa(device, "vkCreatePipelineCache"));
    auto getData = reinterpret_cast<PFN_vkGetPipelineCacheData>(gdpa(device, "vkGetPipelineCacheData"));
    auto destroy = reinterpret_cast<PFN_vkDestroyPipelineCache>(gdpa(device, "vkDestroyPipelineCache"));
    if (!create || !getData || !destroy) return VK_NULL_HANDLE;

    std::vector<uint8_t> initial;
    if (!dir.empty()) initial = readFile(dir + "/" + kFileName);

    VkPipelineCacheCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    ci.initialDataSize = initial.size();
    ci.pInitialData = initial.empty() ? nullptr : initial.data();
    VkPipelineCache cache = VK_NULL_HANDLE;
    if (create(device, &ci, nullptr, &cache) != VK_SUCCESS) {
        cache = VK_NULL_HANDLE;
        if (!initial.empty()) {
            LOGW("vkCreatePipelineCache falló con datos previos; se reintenta vacía");
            initial.clear();
            ci.initialDataSize = 0;
            ci.pInitialData = nullptr;
            if (create(device, &ci, nullptr, &cache) != VK_SUCCESS) cache = VK_NULL_HANDLE;
        }
    }
    if (cache == VK_NULL_HANDLE) {
        LOGW("No se pudo crear el VkPipelineCache");
        return VK_NULL_HANDLE;
    }

    bool startSaver = false;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_caches.find(device);
        if (it != g_caches.end()) {  // otro hilo se adelantó
            destroy(device, cache, nullptr);
            g_lastDevice = device;
            return it->second.cache;
        }
        g_caches[device] = Entry{cache, getData, destroy};
        g_lastDevice = device;
        if (!g_saverStarted) {
            g_saverStarted = true;
            startSaver = true;
        }
    }
    if (initial.empty()) {
        LOGI("Caché de pipelines Vulkan: vacía (%s)", dir.empty() ? "sin directorio" : dir.c_str());
    } else {
        LOGI("Caché de pipelines Vulkan: %zu bytes cargados de %s", initial.size(), dir.c_str());
    }
    if (startSaver) std::thread(saverLoop).detach();
    return cache;
}

void noteCreated(VkDevice device) {
    (void)device;
    g_dirty.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace hyperplay::gfx::pipecache
