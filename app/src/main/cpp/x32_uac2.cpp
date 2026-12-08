#include <jni.h>
#include <aaudio/AAudio.h>
#include <libusb.h>
#include <android/log.h>
#include <sys/time.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr size_t RING_CAP = 65536;
int16_t g_ring[RING_CAP];
std::atomic<size_t> g_writeIdx{0};
std::atomic<size_t> g_readIdx{0};
std::atomic<bool> g_running{false};
std::atomic<int> g_chPairOffset{0};
std::atomic<float> g_peakLevel{0.0f};
int g_channels = 2, g_subslotSize = 4, g_acIface = -1, g_asIface = -1;
libusb_context* g_ctx = nullptr;
libusb_device_handle* g_handle = nullptr;
AAudioStream* g_aaudio = nullptr;
std::thread g_usbThread;
std::vector<libusb_transfer*> g_transfers;

inline void ringPushStereo(int16_t l, int16_t r) {
    size_t w = g_writeIdx.load(std::memory_order_relaxed);
    size_t rIdx = g_readIdx.load(std::memory_order_acquire);
    if (w - rIdx >= RING_CAP - 2) g_readIdx.store(w - (RING_CAP / 2), std::memory_order_release);
    g_ring[w % RING_CAP] = l;
    g_ring[(w + 1) % RING_CAP] = r;
    g_writeIdx.store(w + 2, std::memory_order_release);
}

aaudio_data_callback_result_t aaudioCallback(AAudioStream*, void*, void* audioData, int32_t numFrames) {
    auto* out = static_cast<int16_t*>(audioData);
    size_t rIdx = g_readIdx.load(std::memory_order_relaxed);
    size_t wIdx = g_writeIdx.load(std::memory_order_acquire);
    size_t avail = (wIdx >= rIdx) ? (wIdx - rIdx) : 0;
    size_t needed = static_cast<size_t>(numFrames) * 2;
    size_t toCopy = (avail >= needed) ? needed : avail;
    for (size_t i = 0; i < toCopy; ++i) out[i] = g_ring[(rIdx + i) % RING_CAP];
    for (size_t i = toCopy; i < needed; ++i) out[i] = 0;
    g_readIdx.store(rIdx + toCopy, std::memory_order_release);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

inline int16_t readSampleAs16(const uint8_t* p, int subslot) {
    if (subslot == 4) return static_cast<int16_t>(((int32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24))) >> 16);
    if (subslot == 3) return static_cast<int16_t>((p[2] << 8) | p[1]);
    if (subslot == 2) return static_cast<int16_t>((p[1] << 8) | p[0]);
    return 0;
}

void LIBUSB_CALL isoCallback(libusb_transfer* xfer) {
    if (!g_running.load()) return;
    if (xfer->status == LIBUSB_TRANSFER_COMPLETED) {
        int chOffset = g_chPairOffset.load() * 2;
        int chL = (chOffset < g_channels) ? chOffset : 0;
        int chR = (chL + 1 < g_channels) ? (chL + 1) : chL;
        int frameBytes = g_channels * g_subslotSize;
        int maxSample = 0;
        for (int i = 0; i < xfer->num_iso_packets; ++i) {
            auto& desc = xfer->iso_packet_desc[i];
            if (desc.status == LIBUSB_TRANSFER_COMPLETED && desc.actual_length >= frameBytes) {
                const uint8_t* pkt = libusb_get_iso_packet_buffer_simple(xfer, i);
                int frames = desc.actual_length / frameBytes;
                for (int f = 0; f < frames; ++f) {
                    const uint8_t* fp = pkt + f * frameBytes;
                    int16_t sL = readSampleAs16(fp + chL * g_subslotSize, g_subslotSize);
                    int16_t sR = readSampleAs16(fp + chR * g_subslotSize, g_subslotSize);
                    ringPushStereo(sL, sR);
                    if (std::abs((int)sL) > maxSample) maxSample = std::abs((int)sL);
                    if (std::abs((int)sR) > maxSample) maxSample = std::abs((int)sR);
                }
            }
        }
        float pk = static_cast<float>(maxSample) / 32768.0f;
        float prev = g_peakLevel.load();
        g_peakLevel.store(pk > prev ? pk : prev * 0.85f);
    }
    if (g_running.load()) libusb_submit_transfer(xfer);
}

void cleanupAll() {
    g_running.store(false);
    for (auto* xfer : g_transfers) if (xfer) libusb_cancel_transfer(xfer);
    if (g_usbThread.joinable()) g_usbThread.join();
    for (auto* xfer : g_transfers) if (xfer) { delete[] xfer->buffer; libusb_free_transfer(xfer); }
    g_transfers.clear();
    if (g_aaudio) { AAudioStream_requestStop(g_aaudio); AAudioStream_close(g_aaudio); g_aaudio = nullptr; }
    if (g_handle) {
        if (g_asIface >= 0) libusb_release_interface(g_handle, g_asIface);
        if (g_acIface >= 0) libusb_release_interface(g_handle, g_acIface);
        libusb_close(g_handle); g_handle = nullptr;
    }
    if (g_ctx) { libusb_exit(g_ctx); g_ctx = nullptr; }
    g_acIface = -1; g_asIface = -1;
}
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_x32monitor_app_MainActivity_nativeStart(JNIEnv* env, jobject, jint fd, jint chPairOffset) {
    cleanupAll();
    g_chPairOffset.store(chPairOffset);
    g_writeIdx.store(0); g_readIdx.store(0);
    libusb_set_option(nullptr, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);
    if (libusb_init(&g_ctx) < 0) return env->NewStringUTF("libusb_init failed");
    if (libusb_wrap_sys_device(g_ctx, static_cast<intptr_t>(fd), &g_handle) < 0) {
        cleanupAll(); return env->NewStringUTF("libusb_wrap_sys_device failed");
    }
    libusb_device* dev = libusb_get_device(g_handle);
    libusb_config_descriptor* cfg = nullptr;
    if (libusb_get_active_config_descriptor(dev, &cfg) < 0 || !cfg) {
        cleanupAll(); return env->NewStringUTF("อ่าน USB Config ไม่สำเร็จ");
    }
    uint8_t clockId = 0, epAddr = 0;
    int asAlt = -1, maxPktSize = 0;
    bool isUac2 = false;
    for (int i = 0; i < cfg->bNumInterfaces; ++i) {
        const auto& iface = cfg->interface[i];
        for (int a = 0; a < iface.num_altsetting; ++a) {
            const auto& alt = iface.altsetting[a];
            if (alt.bInterfaceClass == 1 && alt.bInterfaceSubClass == 1) {
                g_acIface = alt.bInterfaceNumber;
                if (alt.bInterfaceProtocol == 0x20) isUac2 = true;
                int pos = 0;
                while (pos + 2 < alt.extra_length) {
                    uint8_t len = alt.extra[pos];
                    if (len < 3 || pos + len > alt.extra_length) break;
                    if (alt.extra[pos + 1] == 0x24 && alt.extra[pos + 2] == 0x0A && len >= 4) clockId = alt.extra[pos + 3];
                    pos += len;
                }
            } else if (alt.bInterfaceClass == 1 && alt.bInterfaceSubClass == 2 && alt.bAlternateSetting > 0) {
                for (int e = 0; e < alt.bNumEndpoints; ++e) {
                    const auto& ep = alt.endpoint[e];
                    if ((ep.bEndpointAddress & 0x80) != 0 && (ep.bmAttributes & 0x03) == 0x01) {
                        int ch = 2, sub = 4, pos = 0;
                        while (pos + 2 < alt.extra_length) {
                            uint8_t len = alt.extra[pos];
                            if (len < 3 || pos + len > alt.extra_length) break;
                            if (alt.extra[pos + 1] == 0x24 && alt.bInterfaceProtocol == 0x20) {
                                if (alt.extra[pos + 2] == 0x01 && len >= 11) ch = alt.extra[pos + 10];
                                else if (alt.extra[pos + 2] == 0x02 && len >= 6) sub = alt.extra[pos + 4];
                            }
                            pos += len;
                        }
                        if (asAlt < 0 || ch == 2) {
                            g_asIface = alt.bInterfaceNumber; asAlt = alt.bAlternateSetting;
                            epAddr = ep.bEndpointAddress; g_channels = ch; g_subslotSize = sub;
                            uint16_t wMax = ep.wMaxPacketSize;
                            maxPktSize = (wMax & 0x07FF) * (((wMax >> 11) & 0x03) + 1);
                        }
                    }
                }
            }
        }
    }
    libusb_free_config_descriptor(cfg);
    if (g_asIface < 0 || epAddr == 0 || maxPktSize <= 0) { cleanupAll(); return env->NewStringUTF("ไม่พบ USB Audio IN"); }
    if (g_acIface >= 0) { libusb_detach_kernel_driver(g_handle, g_acIface); libusb_claim_interface(g_handle, g_acIface); }
    libusb_detach_kernel_driver(g_handle, g_asIface);
    if (libusb_claim_interface(g_handle, g_asIface) < 0) { cleanupAll(); return env->NewStringUTF("Claim USB ไม่สำเร็จ"); }
    if (isUac2 && clockId > 0 && g_acIface >= 0) {
        uint8_t rate48k[4] = {0x80, 0xBB, 0x00, 0x00};
        libusb_control_transfer(g_handle, 0x21, 0x01, (0x01 << 8), (clockId << 8) | g_acIface, rate48k, 4, 1000);
    }
    if (libusb_set_interface_alt_setting(g_handle, g_asIface, asAlt) < 0) { cleanupAll(); return env->NewStringUTF("สลับ AltSetting ไม่สำเร็จ"); }
    AAudioStreamBuilder* builder = nullptr;
    AAudio_createStreamBuilder(&builder);
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSampleRate(builder, 48000);
    AAudioStreamBuilder_setChannelCount(builder, 2);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setDataCallback(builder, aaudioCallback, nullptr);
    aaudio_result_t ar = AAudioStreamBuilder_openStream(builder, &g_aaudio);
    AAudioStreamBuilder_delete(builder);
    if (ar != AAUDIO_OK || AAudioStream_requestStart(g_aaudio) != AAUDIO_OK) { cleanupAll(); return env->NewStringUTF("เปิด AAudio ไม่สำเร็จ"); }
    g_running.store(true);
    for (int i = 0; i < 8; ++i) {
        libusb_transfer* xfer = libusb_alloc_transfer(8);
        auto* buf = new uint8_t[8 * maxPktSize];
        libusb_fill_iso_transfer(xfer, g_handle, epAddr, buf, 8 * maxPktSize, 8, isoCallback, nullptr, 1000);
        libusb_set_iso_packet_lengths(xfer, maxPktSize);
        if (libusb_submit_transfer(xfer) == 0) g_transfers.push_back(xfer);
        else { delete[] buf; libusb_free_transfer(xfer); }
    }
    g_usbThread = std::thread([]() {
        while (g_running.load()) { struct timeval tv{0, 50000}; libusb_handle_events_timeout_completed(g_ctx, &tv, nullptr); }
    });
    std::string msg = "OK (" + std::to_string(g_channels) + "ch, " + std::to_string(g_subslotSize * 8) + "-bit @ 48kHz)";
    return env->NewStringUTF(msg.c_str());
}

extern "C" JNIEXPORT void JNICALL Java_com_x32monitor_app_MainActivity_nativeStop(JNIEnv*, jobject) { cleanupAll(); }
extern "C" JNIEXPORT jfloat JNICALL Java_com_x32monitor_app_MainActivity_nativeGetPeakLevel(JNIEnv*, jobject) { return g_peakLevel.load(); }
extern "C" JNIEXPORT void JNICALL Java_com_x32monitor_app_MainActivity_nativeSetChannelPair(JNIEnv*, jobject, jint chPairOffset) { g_chPairOffset.store(chPairOffset); }
