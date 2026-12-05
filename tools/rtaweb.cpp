// SPDX-FileCopyrightText: 2026 BH2VOQ <https://github.com/BH2VOQ>
// SPDX-License-Identifier: GPL-3.0-or-later
//
// 本文件是 RLPlayer 的一部分，以 GNU 通用公共许可证第 3 版（或更新版本）发布。
// 完整条款见仓库根目录的 LICENSE 文件。
//
// rtaweb.cpp — RLPlayer 网页播放器
//
// 一个常驻的本地服务：
//   * 浏览磁盘上的 WAV 文件
//   * 点一下就用当前参数播放
//   * 参数（滤波器/抖动/采样率/音量/GPU）在页面上直接选
//   * 停止是【协作式】的：置停止标志让播放线程自己收尾，不杀进程（铁律 2）
//
// 只监听 127.0.0.1，不对外网开放。
//
// ---------------- macOS 移植（2026-10-25，PLATFORM.md §13.12）----------------
// 2026-10-25：Windows 专属件已随平台删除（项目转 macOS 单平台）；macOS 侧：
//   * 输出后端 = platform::CoreAudioOutput（§13.9/§13.10 已实测 0 LSB 逐位直通）
//     UI 的 backend 值不动（§10 契约"不要改 UI"）："coreaudio"/空 → CoreAudio 独占（Hog+物理格式），
//     "coreaudio-shared" → CoreAudio shared（OpenSpec.shared 就是照 WASAPI 共享语义设计的）；
//   * naa / upnp / input(采集) / crash_dump / rt_tune(MMCSS)：macOS 首版不支持，
//     API 路由保留并明确报错（页面顶部本来就承诺"选到不可用后端会直接返回原因"）；
//   * ASIO（2026-10-25 task-12）：**整个后端与 /api/asio* 路由已删除**。ASIO 是 Steinberg
//     为绕过 Windows 音频引擎发明的专有协议；macOS 的 CoreAudio 从内核层就是低延迟、
//     bit-perfect 的，没有需要绕过的东西（Yamaha FAQ 原话：CoreAudio 的低延迟性能足够，
//     macOS 环境不需要 ASIO 支持）⟹ 在 macOS 上它不是「做不到」而是「不需要」。
//     等价且更优的方案是 CoreAudio Hog Mode（已实现，见 audio_out_coreaudio.h）。
//   * path_in_exe_dir → platform::module_dir_utf8；QPC/Sleep → steady_clock/sleep_for。
// 2026-10-25：原 Windows 宏守卫（WIN32_LEAN_AND_MEAN / NOMINMAX）随平台删除。
#include <functional>              // 简介后台任务用 std::function 包装（2026-10-23 261023-04）
#include "net/webui.h"
#include "net/ui_page.h"
#include "net/ui_script.h"
#include "net/source_mgr.h"
#include "net/library.h"
#include "net/cast_service.h"      // UPnP/DLNA 投放会话编排（CastManager / CastState / CastStartParams）
#include "net/app_icon.h"
#include "net/zipstore.h"          // 最小 ZIP(STORE)打包：导出诊断 = 一个压缩包(2026-10-22 功能3)
#include "diag/diag.h"
#include "diag/bundle.h"
#include "diag/report.h"
#include "net/feedback_api.h"
#include "net/feedback_redact.h"   // 诊断包脱敏**唯一入口**（F-7 2026-10-27：吸收上游 feedback.h 的规则清单）
#include "net/feedback_api.h"      // 诊断通道探活：watchdog URL 常量
#include "net/update_channel.h"
#include "net/update_check.h"
#include "net/http_client.h"       // 封面在线抓取：http_get/http_post（platform/http.h 的平台封装）
#include "net/json.h"              // /api/lib/cover/prefetch 解析网易 type=10 专辑搜索响应(2026-10-26)
#include "net/update_channel.h"    // 诊断通道探活：当前更新通道与对应 manifest URL
#include "net/update_check.h"      // 诊断通道探活：parse_update_config / kDefaultManifestUrl
#include "net/shuffle_order.h"     // 随机播放排列（纯逻辑，tests/test_shuffle_order.cpp 覆盖）
#include "cover_fetch.h"           // 封面抓取**纯逻辑**（目录穿越/Dice/图片头/负缓存过期，可离线单测）
using rta::net::Library;
using rta::net::SourceManager;
using rta::net::SourceConfig;
using rta::net::SubEntry;
#include "engine/pipeline.h"
#include "engine/preset_profiles.h"   // 官方推荐预设的纯决策层（2026-10-25 三档 → 2026-10-26 四档；离线单测 tests/test_preset_profiles.cpp）

#include "audio/wav.h"
#include "audio/audio_loader.h"
#include "audio/media_info.h"
#include "audio/output_bit_depth.h"
#include "audio/bp_verdict.h"      // bit-perfect 结论的唯一实现（信号链 / status / 诊断共用）
#include "audio/render_loop.h"     // 渲染主循环(含 RENDERFAIL 遥测;测试与 rtaweb 共用同一份)
class CoreAudioSink;   // 本文件后部定义；render_loop 的 mac 遥测分支要用（前向声明）
#include "audio/rate_pick.h"       // 输出采样率选择的纯逻辑(可离线单测;2026-10-22 第二首按 44100 开流事故)
#include "audio/rate_family_policy.h"  // U5：PCM 采样率族策略（prefer|strict|compatible，v3.3.11 移植）
#include "platform/path.h"
#include "platform/audio_out_factory.h"   // macOS：CoreAudioOutput（PLATFORM.md §13.9/§13.10）
#include "platform/macos/audio_in_coreaudio.h"   // 输入采集（AUHAL input；§13.13）

// 渲染主循环迁到 rta::render 后，本文件的各后端实现继续用短名（历史上就是全局名）
using rta::render::OutSink;
using rta::render::SinkOpenOpts;
#include "analysis/track_health.h"     // F-5：/api/track/health 音质体检（含 quality 19 项）
#include "analysis/health_store.h"     // 1.1.4：/api/health 缓存键用强文件身份（mtime/size/ctime/inode/dev）
#include "analysis/waveform.h"     // U2 包2：/api/waveform 的峰值包络（算法在包1，本包只做解码接线+缓存）
#include "analysis/waveform_limits.h"   // 2026-11-16：整段回退的内存上限 + 无界 codec 估算（纯逻辑，可单测）
#include "analysis/version_compare_json.h" // F-8: reachable comparison and valid JSON
#include "meta/artwork.h"            // F-4：艺人头像全信源调度（provider.h 能力矩阵派生）
#include "meta/enrich.h"            // 单曲元数据补全编排(播放触发 + /api/enrich + /api/meta 兜底)
#include "meta/writeback.h"         // P2 标签写回(remux + PCM 逐位门禁;/api/writeback 三端点)
#include "meta/knowledge.h"         // P3 资料层直连与缓存(/api/entity/knowledge)
#include "meta/async_job.h"          // 1.1.5-beta2 M-12：knowledge 后台 job 去重状态机（纯逻辑）
#include "meta/track_identity.h"    // 1.1.5-beta2 M-13：文件名兜底解析（纯逻辑）
#include "meta/retrieval.h"         // P3 资料层③ AI 综合检索(/api/entity/summary)
#include "meta/discogs.h"           // P3 资料层④b Discogs 版本推荐(/api/entity/versions)
#include "meta/statusflags.h"       // gpu/gpuUsed 组合语义（用户 261024-04 #8，/api/status 与 /api/signal 同源）
#include "meta/lyrics_ai.h"          // 1.1.7.90 歌词 AI：翻译/音译/假名/繁体（/api/lyrics/ai，上游 v3.3.11 移植）
#include "dsp/filter_families.h"
#ifdef RL_FILTER_DETAIL_BUILT
#include "filter_detail.generated.h"
#endif
#include "dsp/filter_family.h"      // U8：滤波器族标注（/api/filters 的 family / familyLabel）
#include "dsp/oversample_peak.h"
#include "dsp/eq_text.h"
#include "dsp/ir_resample.h"
#include "dsp/peq.h"               // 261024-02 #6：20 段参数均衡（RBJ 双二阶，float64 系数 / float32 处理）
#include "dsp/opra.h"
#include "dsp/dop.h"
#include "dsp/dsd_rate_convert.h"
#include "dsp/room_api.h"        // R-1：房间测量端点层（授权/计划/状态机）
#include "dsp/mic_cal.h"        // U4：测量麦克风校准曲线（/api/miccal 导入 + 测量→算校正扣除）
#include "platform/macos/room_transport_coreaudio.h"   // F-3：同族整数倍 DSD→DSD 速率转换
#include "dsp/modulator.h"
#include "dsp/sdm_output_policy.h"   // U12：1-bit SDM 输出拐点准入（保存/开流前置闸门的唯一判定实现）
#include "dsp/direct_sdm.h"
#include "audio/direct_dsd_plan.h"
#include "audio/dop_padding.h"   // 1.1.2 P0-3：DoP 尾块合法静音（0x05/0xFA 交替）
#include "version.h"
// 2026-10-25（单进程合并）：本文件同时是「独立 CLI 的全部实现」和「进程内 embedded 核心」。
// rlapp_core.h 声明 start_embedded/dispatch/exit_requested/stop_embedded/cli_main，
// 实现放在本文件末尾（同一翻译单元，绝不复制业务代码）。mac 壳 tools/mac_host.mm 只包含
// 这个头文件 + 链接 rlapp_core.cpp（后者 = 本文件的库构建形态）。
#include "rlapp_core.h"
#include <cstdio>
#include <string>
#include <vector>
#include <sstream>
#include <fstream>
#include <map>
#include <thread>
#include <atomic>
#include <mutex>
#include <algorithm>
#include <filesystem>
#include <chrono>
#include <random>
#include <deque>
#include <condition_variable>
#include <memory>
#include <set>
#include <map>
#include <unordered_map>           // 封面抓取的查询词去重表（CoverTermCache）
#include <ctime>
#include <csignal>
#include <cstdlib>                 // strtol：--port 严格解析（2026-10-25 等号形式）
#include <limits>

namespace fs = std::filesystem;
using namespace rta;
using namespace rta::audio;
namespace eng = rta::engine;

// 2026-10-25：原「非 Windows」条件守卫已去掉（macOS 单平台，内容无条件生效）。
// ---------------- macOS 替身层（Windows 专属件的非 Windows 等价物）----------------
// rt_tune.h 是 MMCSS（avrt），crash_dump.h 是 dbghelp——macOS 没有这两样。
// 播放线程与 STARTUP 横幅引用它们的接口，这里给行为等价或"如实为空"的替身。
#include <sys/sysctl.h>
#include <unistd.h>
#include <netdb.h>
#include <arpa/inet.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach-o/dyld.h>
#endif

namespace rta::crash {
inline void install() {}   // macOS 无 MiniDump；信号崩溃由系统 .crash 报告承接
}

namespace rta::diag {
inline std::string os_version_string() {
    char buf[256] = {0};
    size_t len = sizeof(buf) - 1;
    if (::sysctlbyname("kern.osproductversion", buf, &len, nullptr, 0) != 0) return "macOS(未知版本)";
    return "macOS " + std::string(buf);
}
inline std::string cpu_brand() {
    char buf[256] = {0};
    size_t len = sizeof(buf) - 1;
    if (::sysctlbyname("machdep.cpu.brand_string", buf, &len, nullptr, 0) != 0) return "(未知 CPU)";
    return std::string(buf);
}
inline std::string read_tester() {   // Windows 版读 exe 同目录 tester 文件；mac 同目录同名
    return std::string();
}
} // namespace rta::diag

// 2026-10-25：CastState 替身已删除 —— UPnP/DLNA 投放已在 macOS 打通（cast_service.h 真实现，
// SSDP 发现 + 本地 HTTP 供源 + AVTransport 全链 POSIX 移植），/api/status 直接用真实 CastState。

// RtTune 替身：macOS 的实时调度由 AUDIOUNIT/线程 QoS 承接，播放线程不需要显式 MMCSS。
struct RtTune {};
namespace rta::audio {
inline RtTune apply_playback_tuning() { return RtTune{}; }
inline void release_playback_tuning(RtTune&) {}
} // namespace rta::audio

// 进程号（Windows: GetCurrentProcessId；POSIX: getpid）
static unsigned long current_pid() {
    return (unsigned long)::getpid();
}

// CoreAudio 设备枚举（/api/devices、速率探测、信号链 device 名共用）。
// deviceId 约定与 platform 层一致：十进制 AudioDeviceID 字符串。
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
// ⚠️ CoreAudio 的 C 结构 ::AudioBuffer 与 rta::audio::AudioBuffer 撞名：裸用一律限定化（见下方词边界替换）
struct MacDevInfo {
    std::string id, name;
    bool isDefault{false};
    bool hasOutput{false};
    uint32_t nominalRate{0};
    int channels{0};
    int mixBits{0};
    std::string mixFmt{"unknown"};
    uint32_t transportType{0}; // CoreAudio fourCC, read-only evidence; zero means unknown
};
static std::string mac_cfstr(CFStringRef s) {
    if (!s) return "";
    const CFIndex len = ::CFStringGetLength(s);
    const CFIndex max = ::CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string out((size_t)max, '\0');
    if (!::CFStringGetCString(s, out.data(), max, kCFStringEncodingUTF8)) return "";
    out.resize(std::strlen(out.c_str()));
    return out;
}
static std::vector<MacDevInfo> mac_enum_devices() {
    std::vector<MacDevInfo> out;
    AudioObjectPropertyAddress addr{kAudioHardwarePropertyDevices,
                                    kAudioObjectPropertyScopeGlobal,
                                    kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (::AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, nullptr, &size) != noErr || !size)
        return out;
    const size_t n = size / sizeof(AudioDeviceID);
    std::vector<AudioDeviceID> devs(n);
    if (::AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &size, devs.data()) != noErr)
        return out;
    // 默认输出设备
    AudioDeviceID defId = kAudioObjectUnknown;
    UInt32 dsz = sizeof(defId);
    AudioObjectPropertyAddress daddr{kAudioHardwarePropertyDefaultOutputDevice,
                                     kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    const bool hasDef = ::AudioObjectGetPropertyData(kAudioObjectSystemObject, &daddr, 0, nullptr, &dsz, &defId) == noErr;
    for (AudioDeviceID d : devs) {
        MacDevInfo mi;
        mi.id = std::to_string((unsigned)d);
        mi.isDefault = hasDef && d == defId;
        UInt32 transportBytes=sizeof(mi.transportType);
        AudioObjectPropertyAddress transportAddress{kAudioDevicePropertyTransportType,kAudioObjectPropertyScopeGlobal,kAudioObjectPropertyElementMain};
        if(::AudioObjectGetPropertyData(d,&transportAddress,0,nullptr,&transportBytes,&mi.transportType)!=noErr)mi.transportType=0;
        CFStringRef name = nullptr;
        UInt32 nsz = sizeof(name);
        AudioObjectPropertyAddress naddr{kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal,
                                         kAudioObjectPropertyElementMain};
        if (::AudioObjectGetPropertyData(d, &naddr, 0, nullptr, &nsz, &name) == noErr && name) {
            mi.name = mac_cfstr(name);
            ::CFRelease(name);
        }
        // 有没有输出流
        AudioObjectPropertyAddress ostream{kAudioDevicePropertyStreams,
                                           kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
        UInt32 osz = 0;
        mi.hasOutput = ::AudioObjectGetPropertyDataSize(d, &ostream, 0, nullptr, &osz) == noErr && osz > 0;
        // 当前标称率
        Float64 rate = 0; UInt32 rsz = sizeof(rate);
        AudioObjectPropertyAddress raddr{kAudioDevicePropertyNominalSampleRate,
                                         kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
        if (::AudioObjectGetPropertyData(d, &raddr, 0, nullptr, &rsz, &rate) == noErr) mi.nominalRate = (uint32_t)rate;

        // Q-1: CoreAudio 输出流混音声道数与流格式探测
        if (mi.hasOutput) {
            AudioObjectPropertyAddress saddr{kAudioDevicePropertyStreamConfiguration,
                                             kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
            UInt32 csz = 0;
            if (::AudioObjectGetPropertyDataSize(d, &saddr, 0, nullptr, &csz) == noErr && csz > 0) {
                std::vector<uint8_t> abuf(csz);
                ::AudioBufferList* abl = reinterpret_cast<::AudioBufferList*>(abuf.data());
                if (::AudioObjectGetPropertyData(d, &saddr, 0, nullptr, &csz, abl) == noErr) {
                    for (UInt32 bi = 0; bi < abl->mNumberBuffers; ++bi) {
                        mi.channels += abl->mBuffers[bi].mNumberChannels;
                    }
                }
            }
            AudioStreamBasicDescription asbd{};
            UInt32 fsz = sizeof(asbd);
            AudioObjectPropertyAddress faddr{kAudioDevicePropertyStreamFormat,
                                             kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
            if (::AudioObjectGetPropertyData(d, &faddr, 0, nullptr, &fsz, &asbd) == noErr) {
                if (asbd.mSampleRate > 0) mi.nominalRate = (uint32_t)asbd.mSampleRate;
                mi.mixBits = (int)asbd.mBitsPerChannel;
                if (asbd.mFormatFlags & kAudioFormatFlagIsFloat) mi.mixFmt = "float32";
                else if (asbd.mFormatFlags & kAudioFormatFlagIsSignedInteger) mi.mixFmt = "pcm";
                else mi.mixFmt = "pcm";
            }
            if (mi.channels <= 0) mi.channels = 2;
            if (mi.nominalRate <= 0) mi.nominalRate = 44100;
            if (mi.mixBits <= 0) mi.mixBits = 32;
            if (mi.mixFmt.empty() || mi.mixFmt == "unknown") mi.mixFmt = "float32";
        }

        out.push_back(std::move(mi));
    }
    return out;
}
// 统一"找设备显示名/id"：devId 为空取默认输出设备，否则按 id 精确匹配
// （Windows 侧对应 WasapiOutput::enumerate() + isDefault/id/name 的三处内联循环）。
static void mac_find_dev(const std::string& devId, std::string& name, std::string& id) {
    for (const auto& d : mac_enum_devices()) {
        if (!d.hasOutput) continue;
        const bool hit = devId.empty() ? d.isDefault : (d.id == devId);
        if (hit) { name = d.name; id = d.id; return; }
    }
    if (name.empty()) name = devId.empty() ? std::string("默认音频设备") : devId;
}


// 路径 <-> UTF-8 字符串（C++20 的 u8string 返回 char8_t，不能直接当 std::string 用）
static std::string pathToUtf8(const fs::path& p) {
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

static rta::dsp::Shaper parse_shaper(const std::string& s) {
    std::string u = s;
    std::transform(u.begin(), u.end(), u.begin(), [](unsigned char c) { return (char)std::toupper(c); });
    if (u == "NONE")   return rta::dsp::Shaper::None;
    if (u == "NS1")    return rta::dsp::Shaper::NS1;
    if (u == "NS4")    return rta::dsp::Shaper::NS4;
    if (u == "NS5")    return rta::dsp::Shaper::NS5;
    if (u == "NS9")    return rta::dsp::Shaper::NS9;
    if (u == "LNS15")  return rta::dsp::Shaper::LNS15;
    if (u == "RPDF")   return rta::dsp::Shaper::RPDF;
    if (u == "TPDF")   return rta::dsp::Shaper::TPDF;
    if (u == "GAUSS1") return rta::dsp::Shaper::Gauss1;
    if (u == "SHAPED") return rta::dsp::Shaper::Shaped;
    return rta::dsp::Shaper::None;
}

// ---------------- 参数 ----------------
struct PlayParams {
    std::string file;
    std::string filter;      // 1x（44.1/48k）用；空 = 默认 Kaiser
    std::string filterNx;    // Nx（>=88.2k）用；空则沿用 filter
    std::string shaper = "none";
    std::string rate = "max";        // 默认自动跟随设备最高支持率
    // U5（Windows v3.3.11 移植）：PCM 采样率族策略（prefer | strict | compatible）。
    // ★ 本包默认 compatible（上游默认 prefer）：升级后「44.1k 源 + 只支持 48k 族的设备」
    //   仍能出声，不制造无声回归；要严格同族/优先同族由设置页显式切换。
    std::string rateFamilyPolicy = "compatible";
    double volume = 0.0;
    bool   gpu = false;
    bool   loudness = false;
    bool   isp = true;         // 过采样峰值保护
    bool   twoStage = true;    // 两段式升频
    int    dsd = 0;            // 0 = PCM；64/128/256 = DoP 封装的 DSD
    int    modOrder = 5;       // SDM 调制器阶数
    std::string modFamily = "dsd";     // SDM 调制器族：dsd | chebyshev | ec | ahm
    double oobGain = 5.0;              // Chebyshev 带外增益 dB
    int    ahmBits = 8;                // AHM 多电平位深 (6~8 bit)
    std::string gpuVendor = "auto";   // auto | amd | nvidia | off
    bool   dsdNative = false;         // true = 走 Native DSD（Windows 专有驱动通道；本平台不可用，会明确报错）
    bool   directSdm = false;         // true = DirectSDM：源 DSD 与目标同速率时逐位直通（要求 0 dB、无 PCM 处理）
    int    bufferMs = 100;

    // ---- ReplayGain / Album Gain ----
    std::string rgMode = "off";       // off | track | album
    double      rgPreamp = 0.0;       // 前级增益 dB（-15.0 ~ +15.0，默认 0.0）
    bool        rgPreventClip = true; // 防削波保护（默认 true）

    // ---- 输出后端 / 多声道 / 每声道微调 ----
    std::string sdmFilter;            // SDM（DSD 输出）用的 1x 滤波器；空 = 沿用 filter
    std::string sdmFilterNx;          // SDM 用的 Nx 滤波器；空 = 沿用 filterNx
    // 2026-10-25（默认值纠正）：这些 value 名是 UI 契约（前端下拉的 value 未变），
    // 但 macOS 上的真实语义已经不同 —— 注释必须说清，否则后来者会以为还在用 WASAPI。
    //   "coreaudio"        → CoreAudio 独占（AUHAL + Hog Mode）
    //   "coreaudio-shared" → CoreAudio 共享（系统混音）
    //   "naa"           → macOS 不可用（make_sink 返回必然 open 失败的 sink；UI 已移除该项）
    //   "upnp"          → UPnP/DLNA 投放（CastManager）
    //   "null"          → 只跑 DSP 不出声
    // Hog 独占是独立开关（2026-10-25 从 shared 拆出来，方案 C）。
    //   true  = 抢 Hog ⟹ 真独占（其他 App 声音被屏蔽）；代价是系统音量条 / 音量键失效 ——
    //           这是 macOS Hog Mode 的机制限制（实测：Hog 中其它进程改音量无效），
    //           音量只能用本程序的音量条调。
    //   false = 不抢 Hog ⟹ 系统音量全程可用，但设备所有权不独占。
    // ★ 2026-11-09 用户明确要求「独占功能要默认开启」⟹ 默认改为 true。
    //   这与"bit-perfect 不要求 Hog"并不矛盾：Hog 只保证设备所有权独占，
    //   位流是否被改由采样率/位深/增益/处理链决定（见 src/audio/bp_verdict.h）。
    //   Hog 打开的真实价值是「别的声音不会插进来一起播」，代价是系统音量失效。
    bool hogExclusive = true;
    std::string backend = "coreaudio";   // 默认 = CoreAudio 独占（等价 WASAPI 独占语义）
    std::string naaHost;              // NAA 端点 host:port（macOS 不可用，仅老 conf 兼容）
    std::string upnpDev;              // UPnP/DLNA 渲染器（设备描述 URL；后端 = upnp 时使用）
    int    outChannels = 0;           // 0 = 跟随源
    double trim[8] = {0,0,0,0,0,0,0,0};   // 每声道增益 dB

    // ---- 输入 ----
    std::string inBackend = "none";   // none | wasapi（macOS 上 "coreaudio" = CoreAudio 输入）
    std::string inDevice;
    int    inOffset = 0;
    int    inBufferMs = 100;
    bool   inMonitor = false;

    // ---- 完整设置（设置页用）----
    std::string device;          // 输出设备 id，空 = 默认设备
    int    bits = 0;             // 0 = 24（或 DSD 时固定 24）
    int    taps = 0;             // 0 = 用滤波器预设的抽头数
    int    minTapsPerInput = 0;  // 0 = 用滤波器预设的每相位地板；>0 手动覆盖
    double atten = 0.0;          // 0 = 用预设的阻带衰减
    double transition = 0.0;     // 0 = 用预设的过渡带
    std::string phase;           // "" = 预设 | "linear" | "minimum"
    double modCutoff = 0.0;      // kHz，0 = 100 kHz
    double modDither = -1.0;     // <0 = 默认 0.01
    std::string convIr;          // 卷积 IR 的 WAV 路径（空 = 不做卷积）
    std::string eqFile;          // EQ 文本（REW / AutoEq 格式）
    bool   convGpu = false;
    double volRamp = 0.0;        // 音量渐变毫秒，0 = 200

    std::string dsdKind = "fir";     // DSD 源抽取器：fir | iir | cic
    std::string dsdConv = "narrow";  // DSD 源 Conversion 预设：narrow | wide | xfi
    bool        dsd2Stage = true;    // DSD 源两级抽取（CIC 4x + 短 FIR），默认开启

    // 2026-10-24（261024-02 #8）：源文件真实位深（16/24/32）。解码器给的是容器位深（flac 一律 32），
    // 用容器位深判"位深降低"会误报（16bit 源 → 24bit 输出明明没降低）。
    int    srcBits = 0;
    // ---- CUE 分轨播放区间（2026-10-25）----
    // 一张 .cue 把整轨文件切成 N 首：库里这 N 条的 path 完全相同，位置由 cueOff/cueLen 给出
    //（见 src/net/library.h 的 LibTrack）。播放侧只认"秒"，所以这里用 cueStart/cueEnd 两个浮点：
    //   cueStart < 0  ⟹ 整首（旧行为，负向对照就是这一档）
    //   cueEnd   < 0  ⟹ 到文件末尾
    // 语义（三条都不能含糊）：
    //   · 区间是**播放区间**：前 cueStart 帧一个都不写给设备，到 cueEnd 正常结束；
    //   · ps.total 按 (cueEnd-cueStart) 算 ⟹ 进度条/时长是本轨的，不是整轨的；
    //   · seek 的 pos 语义落在本区间内（0 = 本轨开头）。
    // 给了 cueStart 却读不了/越界 ⟹ **明确报错**，绝不静默从头播（那样用户只会以为 cue 没生效）。
    double cueStart = -1.0;
    double cueEnd   = -1.0;
    bool   cueStartInvalid = false;
    bool   cueEndInvalid   = false;
    bool   hasIndex        = false;
    bool   indexValid      = false;
    size_t queueIndex      = 0;
    std::string remoteId;        // 远程曲目 id（Subsonic）
    std::string remoteSuffix;    // 远程文件后缀，决定缓存文件名
    std::string remoteTitle;

    // ---- 2026-10-25（耳机 EQ 切换"没变化" 修复）：起播即定位 ----
    // 为什么必须有这个字段：播放中切换 OPRA 预设时 EQ 链变了，Pipeline 必须重建；
    // 而"重建 + 从第 0 帧重播"等于把用户刚听到的位置丢掉 —— 用户会听到"从头开始"，
    // 于是判定"EQ 切换把播放搞乱了"而不是"EQ 变了"。用这个比例让新管线直接从
    // 原采样帧继续输出：听感上只有 EQ 的差别，没有跳回开头。
    //   取值域：(-1, 0] = 不定位（正常从头播）；(0, 1) = 从 frac 处起播。
    //   消费点：play_one_impl 里生产者线程的 pos 起点 + ps.played 起点（同源，见那里的注释）。
    double initialSeekFrac = -1.0;
};

// ---------------- 播放状态 ----------------
struct PlayerState {
    std::mutex  mtx;
    std::thread th;
    std::atomic<bool> stop{false};
    std::atomic<double> seekReq{-1.0};   // 跳转目标（0..1 的比例），-1 表示无请求
    std::atomic<bool> pauseReq{false};   // HTTP 线程置位，播放线程响应
    std::atomic<bool> paused{false};     // 实际是否处于暂停
    std::atomic<bool> playing{false};
    std::atomic<size_t> played{0};
    std::atomic<size_t> total{0};
    std::string current;
    std::string error;
    std::string info;
    std::string signal;       // 本次播放的信号链快照（JSON），供界面画"每一环"
    // 真实 Hog 独占请求与持有状态（2026-10-30 用户拍板：status 不得用设置偏好当实际持有）
    std::atomic<bool> hogRequested{false};
    std::atomic<bool> hogAcquired{false};
    // 2026-10-23（用户 261023-02 #1）：本次播放的 bit-perfect 结论（direct/yes/no）+ 原因。
    // 在信号链 JSON 生成处一并写入，/api/status 直接带出，供底栏常驻徽标使用。
    std::string bpState;
    std::string bpWhy;
    rta::audio::BpInputs bpInputs;
    bool bpInputsKnown = false;
    // U5（v3.3.11）：本次播放实际生效的 PCM 采样率族策略与跨族结论。
    // 由 play_one_impl 起播时写入；/api/status 与信号链 JSON 带出（空 = 投放/未确定）。
    std::string rateFamilyPolicy;      // prefer | strict | compatible
    bool        rateCrossFamily = false;
    // ---- 输出格式自证（2026-10-26，debug/20261026-02 F-5）----
    // 为什么必须由后端给：底栏只拿到 outRate，而 **DoP 的 outRate 是载波率**
    // （DSD128 / 48k 族 = 6144000/16 = 384000），和"PCM 升频到 384k"的数字一模一样。
    // 用户看到 384000 会判断"选了 DSD 却变成 PCM 升频"（上游踩过这个坑）；
    // 后端不把 dsdRate 交出来，这个误解永远无法自证。
    //   outMode     输出通道模式：coreaudio（独占）/ shared（共享）/ null / upnp
    //               ★ mac **没有** wasapi / asio / native 这些值（ASIO 整段已删；
    //                 Native DSD 在 mac 不存在，/api/play 直接拒绝 dsdnative=1）。
    //               "" = 本进程还没播过任何东西（未知，不是"pcm"）
    //   dsd         实际输出的 DSD 档位（64/128/256/512；PCM = 0）
    //   dsdRate     实际 1-bit **有效码率**（DSD128 = 6144000；PCM = 0）
    //   carrierRate DoP 的 **PCM 载波率** = dsdRate/16（就是 ps.outRate 那个数；
    //               DSD128 = 384000；PCM = 0）。两个数都给，用户才不会把载波当 PCM 降级
    //   modFamily   调制器族（PCM / DirectSDM 直通 = 空，因为没有调制器参与）
    //   modOrder    **实际生效**的阶数（stable_sdm_order 可能按稳定性下调，不是用户填的）
    //   fallbackWhy 非空 = 本次实际输出与用户请求不一致的**中文**原因（空 = 没降级）
    std::string outMode;
    int         outDsdLevel    = 0;
    uint32_t    outDsdRate     = 0;
    uint32_t    outCarrierRate = 0;
    std::string outModFamily;
    int         outModOrder    = 0;
    std::string outFallbackWhy;
    // ---- 1.1.2 AirPlay 输出适配（AP-1.8）：本次输出的传输与延迟自证 ----
    // 与 outMode/outFallbackWhy 同源同时机写入（起播时探一次），不给 /api/status 的 400ms
    // 轮询增加任何 CoreAudio 属性查询。空/0/false = 未知，绝不拿猜测值填充。
    std::string outTransport = "unknown";   // airplay | usb | builtin | ...
    bool        outLatencyKnown = false;    // 系统属性读到了才为 true
    double      outLatencyMs = 0.0;         // 系统属性换算值（不是端到端实测）
    std::string outLatencySource = "none";  // 这个数从哪来
    bool        outSharedOnly = false;      // AirPlay 等仅共享端点
    double outRate = 0;
    int    outBits = 0;
    // 2026-11-09（用户截图：48000→44100 被标成「GPU 升频」）：
    // 底栏与信号链要判"升频还是降采样"，就必须拿到**源采样率**。
    // 以前 /api/status 的 inRate 只在投放模式给值，本地恒为 0 ⟹ 前端只能靠
    // why 文案里有没有「重采样」三个字猜方向，于是降采样被标成升频。
    // 这里与 outRate 同源同时机写入（起播时一次），不增加轮询开销。
    uint32_t inRate = 0;
    // 本次播放的实际重采样规划抽头摘要（与 /api/signal 同源，来自 summarize_resampler_plan）
    bool     resampleTwoStage = false;
    int      resampleNominalTaps = 0;
    int      resampleTapsPerInput = 0;
    int      resampleTapsPerPhase = 0;
    int      resampleStage1Taps = 0;
    int      resampleStage2Taps = 0;
    uint64_t resampleActualTaps = 0;
    // ---- ReplayGain / Album Gain 状态 ----
    std::string rgMode = "off";
    double      rgAppliedDb = 0.0;
    bool        rgClipLimited = false;
    std::string rgSource;
    std::string rgNote;
    // 2026-10-24（用户 261024-04 #8：bit-perfect 时信号链没绿点、右下角 GPU 图标还亮着）：
    //   gpu 只有 render_loop 在 RQ.gpu 置位时写 true（见 rtaweb.cpp 的 rl.gpuOut 接线），
    //   而 **正常播放路径从不复位它** —— 于是一旦本进程里有一首走过 GPU 升频，后面所有曲目
    //   （包括不重采样的 bit-perfect 直通）都显示"在用 GPU"。现在：每次播放开始都复位，
    //   并且 /api/status 的 gpu 改成"可用性"、另加 gpuUsed 表达"本次真的参与了"。
    bool   gpu = false;        // 本次播放是否由 GPU 升频（render_loop 写，PLAY 入口复位）
    // 本次播放 IR 卷积是否真的跑在 GPU 上（PipelineStats::usedGpuConvolution 写；DLL 缺失/失败= false）
    std::atomic<bool> gpuConvUsed{false};
    std::atomic<long long> dbgPad{0}, dbgSkips{0};   // 诊断：设备侧水位与欠载跳过次数
    std::atomic<double> volDb{0.0};    // 用户当前请求的音量（拖动滑块即时生效）
    std::atomic<double> startDb{0.0};  // 本次播放起点音量（DSP 里已按它做过抖动量化）
    bool rawVolumeLocked = false;      // 原始 DSD 逐位直通期间锁定软件音量（只读锁，需在 mtx 下读写）

    // 耗时统计（ROADMAP P6a 可观测性）
    std::atomic<long long> decodeMs{0};     // 解码总耗时 (ms)
    std::atomic<long long> ffmpegMs{0};     // 临时 WAV 转码写耗时 (ms)
    std::atomic<long long> wavReadMs{0};    // 临时 WAV / WAV 读取耗时 (ms)
    std::atomic<long long> dspChunkUs{0};   // 最近一块 DSP 处理耗时 (微秒)
    std::atomic<long long> dspTotalUs{0};   // 累计 DSP 处理耗时 (微秒)
    std::atomic<long long> dspChunks{0};    // 处理的 DSP 块数

    // ---- 播放线程生命周期（2026-10-25 并发化配套）----
    // 旧版 HTTP 是单线程串行，ps.th 的「停→join→重新起线程」天然互斥。
    // 改成每连接一个工作线程后，多个请求可能同时点播放/停止/切歌，于是出现两个真 UB：
    //   ① 对 joinable 的 std::thread 赋值 = std::terminate（整个进程消失）；
    //   ② 两个线程同时 join 同一个 thread 也是 UB。
    // 修法：所有「停/join/起线程」都在这把 ctlMtx 下串行（锁序固定 ctlMtx → g_q.mtx，
    // 播放线程自身只拿 g_q.mtx，不会反向，因此没有死锁环）。
    std::mutex ctlMtx;

    void joinIfDone() {
        std::lock_guard<std::mutex> lk(ctlMtx);
        joinIfDoneLocked();
    }
    // 调用方已持有 ctlMtx 时用这个（避免同一把锁重入）
    void joinIfDoneLocked() {
        if (th.joinable()) th.join();
    }
    // 起新播放线程：同样必须在 ctlMtx 下，先 join 掉旧的再接管 th
    void startLocked(std::thread t) {
        if (th.joinable()) th.join();
        th = std::move(t);
    }
    // 一次原子操作：停旧播放线程 → join → 清 stop → 起新的。
    // 三个播放入口（/api/play、/api/lib/play、/api/skip）都走这里，
    // 保证并发点播放时不会出现「两个线程都在写 ps.current」或 thread 赋值 terminate。
    template <class Fn>
    void restart(Fn&& makeThread) {
        std::lock_guard<std::mutex> lk(ctlMtx);
        const bool hadThread = th.joinable();
        stop.store(true);
        joinIfDoneLocked();
        stop.store(false);
        if (hadThread) {
            pauseReq.store(false);
            paused.store(false);
            seekReq.store(-1.0);
            hogRequested.store(false);
            hogAcquired.store(false);
        }
        // The joined queue thread writes playing=false on exit. Publish the new
        // session only after that write, while ctlMtx still excludes other starts.
        playing.store(true);
        startLocked(std::thread(std::forward<Fn>(makeThread)));
    }
    // 只停不启（/api/stop、/api/clear、转投投放会话前）：同样原子，避免与并发播放请求撞车
    void stopJoin() {
        std::lock_guard<std::mutex> lk(ctlMtx);
        stop.store(true);
        joinIfDoneLocked();
        stop.store(false);
        pauseReq.store(false);
        paused.store(false);
        seekReq.store(-1.0);
        hogRequested.store(false);
        hogAcquired.store(false);
    }
};
static PlayerState g_ps;

// A loop belongs to one open PCM stream. Requests from an old track or output
// session cannot change the range of a new stream, including another CUE track.
struct TrackLoopState {
    std::mutex mutex;
    std::string id;
    uint64_t generation = 0;
    double duration = 0;
    double cueStart = -1;
    double cueEnd = -1;
    rta::render::PlaybackLoop range;
};
static TrackLoopState g_trackLoop;

struct TrackLoopSession {
    TrackLoopSession(double duration, double cueStart, double cueEnd) {
        std::lock_guard lock(g_trackLoop.mutex);
        g_trackLoop.id = duration >= .5 ? std::to_string(++g_trackLoop.generation) : "";
        g_trackLoop.duration = duration;
        g_trackLoop.cueStart = cueStart;
        g_trackLoop.cueEnd = cueEnd;
        g_trackLoop.range = {};
    }
    ~TrackLoopSession() {
        std::lock_guard lock(g_trackLoop.mutex);
        g_trackLoop.id.clear();
        g_trackLoop.range = {};
    }
};

// 写"输出格式自证"字段（2026-10-26 F-5）。**唯一入口**：字段成组更新，
// 且必须持 ps.mtx —— /api/status 的读线程在同一把锁下取值。
// 调用点不得已经持有 ps.mtx（否则死锁）。
// 分成两个函数：① 每曲起播先 reset 成"未知/PCM"，② 真正走 DSD 的分支再覆盖。
static void set_out_format_state(const char* mode, int dsdLevel, uint32_t dsdBitRate,
                                 uint32_t carrierRate, const std::string& family,
                                 int order, const std::string& fallbackWhy) {
    std::lock_guard<std::mutex> lk(g_ps.mtx);
    g_ps.outMode        = mode ? mode : "";
    g_ps.outDsdLevel    = dsdLevel;
    g_ps.outDsdRate     = dsdBitRate;
    g_ps.outCarrierRate = carrierRate;
    g_ps.outModFamily   = family;
    g_ps.outModOrder    = order;
    g_ps.outFallbackWhy = fallbackWhy;
}
// 起播前复位：不复位的话 /api/status 会把**上一曲**的 outMode 当成本次事实
// （与 ps.gpu 每曲复位同一个教训，见 261024-04 #8）。
// mode 传实际后端模式，dsd/调制字段归零（本曲还没决定是否走 DSD）。
static void reset_out_format_state(const char* mode) {
    set_out_format_state(mode, 0, 0, 0, std::string(), 0, std::string());
    g_ps.hogRequested.store(false);
    g_ps.hogAcquired.store(false);
    // U5：每曲复位族策略结论，避免上一曲的「跨族」标注被当成本曲事实（同 outMode 的教训）。
    {
        std::lock_guard<std::mutex> lk(g_ps.mtx);
        g_ps.rateFamilyPolicy.clear();
        g_ps.rateCrossFamily = false;
        g_ps.rawVolumeLocked = false;
    }
}

// 20 段参数均衡 PEQ（261024-02 #6）：全局单例。播放线程处理音频，HTTP 线程改参数（热更新）。
static std::shared_ptr<rta::dsp::PeqEngine> g_peq;
static std::atomic<bool> g_exitReq{false};
// 2026-10-25：退出中标志。后台 detached 任务看到它就尽量提前收尾
static std::atomic<bool> g_shutdown{false};

// ---------------- 进程内存遥测（2026-10-25 大 DSD 文件"卡死"取证） ----------------
// 为什么必须自己量：外部按秒采样会漏掉解码阶段的瞬时峰值（整曲解成 double 平面只在几秒内存在），
// 而"峰值内存"正是本次事故的核心判据之一。这里既给 /api/status 用，也写进 MEM 日志行。
struct ProcMemInfo { double wsMb = 0.0; double peakMb = 0.0; };
static ProcMemInfo proc_mem() {
    static std::mutex m;
    static double peak = 0.0;
    double ws = 0.0;
#if defined(__APPLE__)
    mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS)
        ws = (double)info.resident_size / (1024.0 * 1024.0);
#endif
    std::lock_guard<std::mutex> lk(m);
    if (ws > peak) peak = ws;
    ProcMemInfo r; r.wsMb = ws; r.peakMb = peak;
    return r;
}
// MEM 行：播放各阶段的内存快照。格式固定，便于 grep / 出报告。
static std::string mem_line(const std::string& stage, const std::string& extra = std::string()) {
    const ProcMemInfo m = proc_mem();
    char b[320];
    std::snprintf(b, sizeof(b), "MEM stage=%s ws=%.1fMB peak=%.1fMB", stage.c_str(), m.wsMb, m.peakMb);
    std::string s = b;
    if (!extra.empty()) s += " " + extra;
    return s;
}
// 播放线程诊断计数（出问题时第一手证据，比猜快得多）
static std::atomic<long long> g_dbgW0{0}, g_dbgPulls{0}, g_dbgWf{0}, g_dbgWr{0}, g_dbgPer{0};
// C2 遥测（2026-10-24 N300 欠载）：dry/dryms/ev/evint/prod 由 render_loop 计数并导出，
// STAT 行是权威输出，这四个原子量只是让 /api/status 也能读到（诊断页/底栏用）。
static std::atomic<long long> g_dbgDry{0}, g_dbgDryMs{0}, g_dbgEv{0}, g_dbgEvInt{0}, g_dbgProd{0};
static std::atomic<double> g_dbgPeak{0.0};    // 最近一个写入周期的峰值（0..1）
static std::atomic<long long> g_dbgClip{0};   // 本次播放的满幅样本数（诊断削波/噪音）
static uint16_t g_uiPort = 8899;
static bool     g_lanOn  = false;
// 2026-10-25（单进程合并）：本进程**当前是否真的有一个本地 HTTP 监听**在服务。
//   * 独立 CLI（rtaweb 可执行文件）：main() 里 WebUi::start 成功后置 true；
//   * 进程内 embedded（rlapp_core，WKURLSchemeHandler 直连 dispatch）：恒 false。
// 存在理由：/api/net 原来无条件回 "port":8899，界面就照着渲染「本机：http://127.0.0.1:8899/」。
// 单进程之后那个端口**根本没人监听**，再这么说就是让用户去点一个死链接（铁律 4：不许假装）。
static std::atomic<bool> g_httpListening{false};
static rta::diag::DiagStartResult g_diagStartup; // initialized before request entry points open

// ---- 后台 detached 任务追踪（元数据补全 / 资料整理）----
// 2026-10-25（单进程合并）：这两类任务原来是纯 detached 线程，进程退出时没人等它们。
// CLI 形态下进程直接消失，系统一并收走；但 embedded 形态是**壳进程继续活着**，这些线程
// 还在摸 MetaStore/Library 单例 —— 所以 stop_embedded 必须给它们一个有界的收尾窗口
// （协作等待，绝不 force-kill；超时就如实记日志，不假装收干净了）。
// 声明放在这里（文件靠前）：两个 detach 点（meta_on_play / summary_job_start_fn）都在下方。
static std::atomic<int> g_bgJobs{0};
static std::mutex g_bgMx;
static std::condition_variable g_bgCv;
// 1.1.5-beta2 M-12：knowledge 后台 job 去重状态机（纯逻辑在 meta/async_job.h）。
// rtaweb 只负责起线程 / 取结果 / 退出闸门，判据全在 JobRegistry 里可单测。
static rta::meta::JobRegistry g_knowledge_jobs;

static void stop_runtime_flags_on_shutdown();

// 尽早置位全局退出标志，与 g_bgMx 互斥锁保护，彻底杜绝 check-then-act 竞态
// 1.1.5-beta2 M-12：同时关掉 knowledge job 表的派发闸门（不 force-kill 在途任务，
// 在途任务仍可 finish；BgJobGuard 负责协作收尾）。
static void set_shutdown_flag() {
    g_knowledge_jobs.shutdown();
    {
        std::lock_guard<std::mutex> lk(g_bgMx);
        g_shutdown.store(true);
    }
    g_ps.stop.store(true);
    stop_runtime_flags_on_shutdown();
    g_bgCv.notify_all();
}

// 检查并登记后台任务：登记检查与 shutdown 使用同一 mutex，避免 check-then-act 竞态。
// 返回 true 表示成功登记，false 表示系统已处于退出中（g_shutdown == true），禁止登记新任务。
static bool bg_job_begin() {
    std::lock_guard<std::mutex> lk(g_bgMx);
    if (g_shutdown.load()) return false;
    g_bgJobs.fetch_add(1);
    return true;
}

static void bg_job_end() {
    g_bgJobs.fetch_sub(1);
    { std::lock_guard<std::mutex> lk(g_bgMx); }   // 与 wait_for 的谓词检查配对（避免丢唤醒）
    g_bgCv.notify_all();
}

// 异常安全 RAII 卫 guard：无论正常结束或发生异常均保证 bg_job_end 归零
class BgJobGuard {
public:
    BgJobGuard() : active_(bg_job_begin()) {}
    ~BgJobGuard() {
        if (active_) {
            bg_job_end();
            active_ = false;
        }
    }
    bool active() const { return active_; }
    BgJobGuard(const BgJobGuard&) = delete;
    BgJobGuard& operator=(const BgJobGuard&) = delete;
private:
    bool active_ = false;
};

// ---- dispatch 并发观测（诊断/测试用；全部 relaxed 原子，不进任何临界区）----
// 见 rlapp_core.h 的说明：用来证明「dispatch 没有被串行化」，而不是靠代码审查自证。
static std::atomic<int>       g_inFlight{0};
static std::atomic<int>       g_peakConcurrent{0};
static std::atomic<long long> g_dispatchCount{0};
static std::mutex g_logMx;
static std::deque<std::string> g_log;
static void dlog(const std::string& s) {
    std::lock_guard<std::mutex> lk(g_logMx);
    if (g_log.size() > 400) g_log.pop_front();
    g_log.push_back(s);
}
static PlayParams  g_params;      // 最近一次播放参数，跳曲时沿用
// 2026-10-25（耳机 EQ 热重载）：g_params 从"只在播放入口写、跳曲时读"变成
// **HTTP 设置线程也会写**（/api/settings 同步 eq/ir/irgpu）。而 /api/skip 与
// prefetch_start 会同时读它 —— 一个 std::string 被边写边读就是真 UB（可能读到
// 半改的指针 ⟹ 崩溃或读到乱码路径）。这把锁只护 g_params 本身，粒度极细。
static std::mutex   g_paramsMtx;
static PlayParams params_snapshot() {
    std::lock_guard<std::mutex> lk(g_paramsMtx);
    return g_params;
}
static void params_store(const PlayParams& p) {
    std::lock_guard<std::mutex> lk(g_paramsMtx);
    g_params = p;
}

// 后端标识历史别名的规范化函数（定义在文件后部 out_mode_of_backend 之前）。
// 前置声明：parseForm / apply_conf_defaults_for_play 都在它之前就要用。
static std::string normalize_backend_id(const std::string& v);

// ---------------- 可观测性（1.0.5）：运行时长 / 构建时间 ----------------
static const std::chrono::steady_clock::time_point g_startTp = std::chrono::steady_clock::now();
static const char* const g_buildTime = __DATE__ " " __TIME__;

// DSD 源抽取设置（P0-4/P0-5）：播放与预解码两条线程都要用，所以放在一个函数里
static void apply_dsd_src_settings(const PlayParams& p) {
    // 2026-11-16：改为「整组快照写入」。原来是拿引用逐字段赋值，
    // 读侧（体检/波形线程）会读到 kind/conversion/twoStage 拼不成一组的半写状态。
    rta::audio::DsdPcmSettings st;
    st.kind = (p.dsdKind == "iir") ? rta::dsp::IntegratorKind::Iir
            : (p.dsdKind == "cic") ? rta::dsp::IntegratorKind::Cic
                                   : rta::dsp::IntegratorKind::Fir;
    st.conversion = rta::dsp::parse_conversion(p.dsdConv);
    st.twoStage = p.dsd2Stage;
    rta::audio::set_dsd_pcm_settings(st);
}

// ---------------- 工具 ----------------
static std::string path_in_exe_dir(const char* name);

// 严格数值解析：整串消费 + 有限值（拒绝空串、尾部垃圾 "12abc"、NaN/Inf）
static bool parse_num_strict(const std::string& s, double& out) {
    if (s.empty()) return false;
    const char* b = s.c_str();
    char* e = nullptr;
    const double v = std::strtod(b, &e);
    if (e == b) return false;
    while (*e == ' ' || *e == '\t' || *e == '\r' || *e == '\n') ++e;
    if (*e != '\0') return false;
    if (!std::isfinite(v)) return false;
    out = v;
    return true;
}

// 严格无符号整数解析：仅接受非空十进制数字，拒绝负号/小数/空白/尾部字符/溢出
static bool parse_size_strict(const std::string& s, size_t& out) {
    if (s.empty()) return false;
    size_t v = 0;
    for (unsigned char c : s) {
        if (c < '0' || c > '9') return false;
        const size_t d = (size_t)(c - '0');
        if (v > (std::numeric_limits<size_t>::max)() / 10) return false;
        const size_t v10 = v * 10;
        if (d > (std::numeric_limits<size_t>::max)() - v10) return false;
        v = v10 + d;
    }
    out = v;
    return true;
}

// 合并 URL 查询串与表单 body（同名键以后出现的 body 为准）
static std::string request_form_params(const rta::net::HttpRequest& rq) {
    std::string combined;
    const size_t qpos = rq.path.find('?');
    if (qpos != std::string::npos && qpos + 1 < rq.path.size()) {
        combined = rq.path.substr(qpos + 1);
    }
    if (!rq.body.empty()) {
        if (!combined.empty()) combined += '&';
        combined += rq.body;
    }
    return combined;
}

// 持 g_ps.mtx 调用：原始 DSD 逐位直通播放期间拒绝非 0 dB 音量写入
static bool write_live_volume_locked(double db) {
    if (g_ps.playing.load() && g_ps.rawVolumeLocked && db != 0.0) return false;
    g_ps.volDb.store(db);
    return true;
}

// ---------------- 设置文件（rlplayer-settings.conf）的并发安全读写（2026-11-16）----------------
// 评审 BLOCKER：POST /api/settings 原来是「读全量 → 合并 → ofstream(trunc) 覆盖写」，无锁：
//   ① 两个并发 POST 各自读旧态再整份写回 ⟹ 后写者抹掉前者的键（用户的设置凭空丢键）；
//   ② trunc 先清零再逐行写，写窗口内 load_conf_map() 读到**空 map** ⟹ /api/play 回落
//      PlayParams 默认 volume=0.0 / backend=coreaudio —— 正是历史上「0 dB 直接出声」
//      那条路径（铁律 1）。
// 现在三件事一起改：
//   * 进程内**递归**互斥：读-改-写全程持锁。必须是递归锁 —— /api/profiles?apply 会递归
//     进 handle() 的 /api/settings（见 profile_request），非递归锁会当场自死锁。
//   * 写盘改成 tmp + flush + close + rename 的**原子替换**：读者要么看到旧的完整文件、
//     要么看到新的完整文件，不存在「读到半截 conf」的中间态。
//   * 读侧与写锁互斥，并记住最近一次成功读到的全量（last-good）。文件暂时缺失/读不到时
//     返回 last-good，**绝不把空 map 交给调用方**（/api/play 因此不会回落到 0 dB）。
//   * 文件状态分三态（Ok / Missing / Empty）：调用方能区分「文件不存在」（首启）与
//     「文件在但某个键缺失」，不再把两者混成同一个空 map。
enum class ConfFileState { Ok, Missing, Empty };

static std::recursive_mutex& conf_mutex() {
    static std::recursive_mutex m;
    return m;
}
// 最近一次成功读到的全量（只在持锁时访问）。
static std::map<std::string, std::string>& conf_last_good() {
    static std::map<std::string, std::string> m;
    return m;
}
static bool& conf_last_good_valid() {
    static bool v = false;
    return v;
}

struct ConfSnapshot {
    ConfFileState state = ConfFileState::Missing;
    std::map<std::string, std::string> kv;
    std::vector<std::string> order;   // 首次出现次序（写回时保持一致，便于人工核对）
};

// 调用方**必须**已持有 conf_mutex()（函数名带 _locked 就是提醒这一点）。
// 文件不可读/空 ⟹ kv 退到 last-good（state 仍如实上报文件本身的状态）。
static ConfSnapshot conf_snapshot_locked() {
    ConfSnapshot s;
    std::ifstream f(path_in_exe_dir("rlplayer-settings.conf"));
    if (!f) {
        s.state = ConfFileState::Missing;
    } else {
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t e = line.find('=');
            if (e == std::string::npos) continue;
            const std::string k = line.substr(0, e);
            if (s.kv.find(k) == s.kv.end()) s.order.push_back(k);
            s.kv[k] = line.substr(e + 1);
        }
        s.state = s.kv.empty() ? ConfFileState::Empty : ConfFileState::Ok;
    }
    if (s.state == ConfFileState::Ok) {
        conf_last_good() = s.kv;
        conf_last_good_valid() = true;
    } else if (conf_last_good_valid()) {
        s.kv = conf_last_good();
        s.order.clear();
        for (const auto& p : s.kv) s.order.push_back(p.first);
    }
    return s;
}

static std::map<std::string, std::string> load_conf_map() {
    std::lock_guard<std::recursive_mutex> lk(conf_mutex());
    return conf_snapshot_locked().kv;
}

// 多态版本（供 /api/play 区分「文件缺失」与「键缺失」）：state 是文件本身的状态。
static std::map<std::string, std::string> load_conf_map(ConfFileState* stateOut) {
    std::lock_guard<std::recursive_mutex> lk(conf_mutex());
    const ConfSnapshot s = conf_snapshot_locked();
    if (stateOut) *stateOut = s.state;
    return s.kv;
}

// 原子替换写全量 kv（调用方必须已持有 conf_mutex()，保证「读-改-写」是一个整体）。
static bool conf_write_all_locked(const std::string& sp,
                                  const std::vector<std::string>& order,
                                  const std::map<std::string, std::string>& kv,
                                  std::string& err) {
    static std::atomic<unsigned long long> seq{0};
    char suffix[96];
    std::snprintf(suffix, sizeof(suffix), ".tmp.%ld.%llu", (long)::getpid(),
                  (unsigned long long)seq.fetch_add(1) + 1);
    const std::string tmp = sp + suffix;
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) { err = "无法写入临时文件"; return false; }
        for (const auto& k : order) {
            const auto it = kv.find(k);
            if (it == kv.end()) continue;
            f << k << "=" << it->second << (char)10;
        }
        f.flush();
        if (!f.good()) { err = "写入未完成"; f.close(); std::remove(tmp.c_str()); return false; }
    }   // ofstream 析构 = close：缓冲区此时已经全部落盘
    if (std::rename(tmp.c_str(), sp.c_str()) != 0) {
        err = "原子替换失败（rename）";
        std::remove(tmp.c_str());
        return false;
    }
    conf_last_good() = kv;
    conf_last_good_valid() = true;
    return true;
}

// ---- UI 模式（listen 聆音模式 / pro 专业模式）后端设置隔离（2026-11-22）----
static std::string normalize_uimode_id(const std::string& v) {
    return (v == "pro") ? std::string("pro") : std::string("listen");
}

static bool is_internal_mode_conf_key(const std::string& k) {
    return k.rfind("mode.", 0) == 0;
}

static bool is_mode_scoped_setting_key(const std::string& k) {
    static const char* const kModeKeys[] = {
        "ui_profile", "rate", "rateFamilyPolicy", "filter", "filterNx", "sdmfilt", "sdmfiltnx",
        "phase", "taps", "mintapsperinput", "atten", "transition", "twostage",
        "dsd", "dsdnative", "directsdm", "shaper", "modorder", "modfamily",
        "oobgain", "ahmbits", "modcut", "moddith", "dsdkind", "dsdconv", "dsd2stage",
        "loudness", "isp", "eq", "ir", "irgpu", "trim",
        "opraproduct", "oprapreset", "opravendor",
        "rg.mode", "rg_mode", "rgmode", "rg",
        "rg.preventClipping", "rg.preventclipping", "rg_preventclipping", "rgpreventclip",
        "rg.preamp", "rg_preamp", "rgpreamp", "preamp"
    };
    for (const char* mk : kModeKeys) {
        if (k == mk) return true;
    }
    return false;
}

static std::string mode_scoped_conf_key(const std::string& mode, const std::string& key) {
    return std::string("mode.") + normalize_uimode_id(mode) + "." + key;
}

static std::string mode_init_conf_key(const std::string& mode) {
    return std::string("mode.") + normalize_uimode_id(mode) + "._init";
}

static void conf_set_ordered(std::map<std::string, std::string>& kv,
                             std::vector<std::string>& order,
                             const std::string& k,
                             const std::string& v) {
    if (kv.find(k) == kv.end()) order.push_back(k);
    kv[k] = v;
}

static void ensure_mode_snapshot_initialized(std::map<std::string, std::string>& kv,
                                             std::vector<std::string>& order,
                                             const std::string& modeRaw) {
    const std::string mode = normalize_uimode_id(modeRaw);
    const std::string initKey = mode_init_conf_key(mode);
    if (kv.find(initKey) != kv.end()) return;
    conf_set_ordered(kv, order, initKey, "1");
    for (const auto& entry : std::map<std::string, std::string>(kv)) {
        if (is_mode_scoped_setting_key(entry.first)) {
            conf_set_ordered(kv, order, mode_scoped_conf_key(mode, entry.first), entry.second);
        }
    }
}

static void sync_active_mode_snapshot(std::map<std::string, std::string>& kv,
                                      std::vector<std::string>& order,
                                      const std::string& modeRaw) {
    const std::string mode = normalize_uimode_id(modeRaw);
    const std::string prefix = std::string("mode.") + mode + ".";
    const std::string initKey = mode_init_conf_key(mode);
    conf_set_ordered(kv, order, initKey, "1");
    std::vector<std::string> stale;
    for (const auto& entry : kv) {
        if (entry.first.rfind(prefix, 0) == 0 && entry.first != initKey) {
            const std::string baseKey = entry.first.substr(prefix.size());
            if (is_mode_scoped_setting_key(baseKey) && kv.find(baseKey) == kv.end()) {
                stale.push_back(entry.first);
            }
        }
    }
    for (const auto& sk : stale) kv.erase(sk);
    for (const auto& entry : std::map<std::string, std::string>(kv)) {
        if (is_mode_scoped_setting_key(entry.first)) {
            conf_set_ordered(kv, order, prefix + entry.first, entry.second);
        }
    }
}

static void switch_mode_conf_state(std::map<std::string, std::string>& kv,
                                   std::vector<std::string>& order,
                                   const std::string& oldModeRaw,
                                   const std::string& newModeRaw) {
    const std::string oldMode = normalize_uimode_id(oldModeRaw);
    const std::string newMode = normalize_uimode_id(newModeRaw);
    sync_active_mode_snapshot(kv, order, oldMode);

    const std::string newInitKey = mode_init_conf_key(newMode);
    const std::string newPrefix = std::string("mode.") + newMode + ".";
    const bool hasTargetSnapshot = (kv.find(newInitKey) != kv.end());

    std::vector<std::string> topModeKeys;
    for (const auto& entry : kv) {
        if (is_mode_scoped_setting_key(entry.first)) topModeKeys.push_back(entry.first);
    }
    for (const auto& tk : topModeKeys) kv.erase(tk);

    if (hasTargetSnapshot) {
        std::vector<std::pair<std::string, std::string>> restored;
        for (const auto& entry : kv) {
            if (entry.first.rfind(newPrefix, 0) == 0 && entry.first != newInitKey) {
                const std::string baseKey = entry.first.substr(newPrefix.size());
                if (is_mode_scoped_setting_key(baseKey)) restored.emplace_back(baseKey, entry.second);
            }
        }
        for (const auto& rp : restored) conf_set_ordered(kv, order, rp.first, rp.second);
    } else {
        conf_set_ordered(kv, order, newInitKey, "1");
    }
    conf_set_ordered(kv, order, "uimode", newMode);
}

// 合并写（/api/settings 的 POST、/api/preset/apply、/api/profiles?apply 共用这一条路径）：
// 读全量 → 覆盖本次的键 → 原子替换。绝不 trunc + 只写本次的键。
static bool conf_merge_write(const std::map<std::string, std::string>& kv, std::string& err) {
    std::lock_guard<std::recursive_mutex> lk(conf_mutex());
    const std::string sp = path_in_exe_dir("rlplayer-settings.conf");
    ConfSnapshot s = conf_snapshot_locked();
    const auto itCurMode = s.kv.find("uimode");
    std::string activeMode = (itCurMode != s.kv.end()) ? normalize_uimode_id(itCurMode->second) : std::string("listen");
    ensure_mode_snapshot_initialized(s.kv, s.order, activeMode);
    const auto itNextMode = kv.find("uimode");
    if (itNextMode != kv.end()) {
        const std::string nextMode = normalize_uimode_id(itNextMode->second);
        if (nextMode != activeMode) {
            switch_mode_conf_state(s.kv, s.order, activeMode, nextMode);
            activeMode = nextMode;
        }
    }
    for (const auto& p : kv) {
        if (is_internal_mode_conf_key(p.first)) continue;
        if (p.first == "uimode") {
            conf_set_ordered(s.kv, s.order, "uimode", normalize_uimode_id(p.second));
            continue;
        }
        conf_set_ordered(s.kv, s.order, p.first, p.second);
        if (is_mode_scoped_setting_key(p.first)) {
            conf_set_ordered(s.kv, s.order, mode_scoped_conf_key(activeMode, p.first), p.second);
        }
    }
    return conf_write_all_locked(sp, s.order, s.kv, err);
}

static std::string jesc(const std::string& s) {
    std::string o; o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
                else o += (char)c;
        }
    }
    return o;
}

// 在顶层 JSON 对象中精确替换指定键对应的数字值（跳过字符串字面量与嵌套结构，不依赖旧值格式）。
static bool replace_json_top_number(std::string& s, const std::string& key, const std::string& numText) {
    const size_t n = s.size();
    const size_t keyLen = key.size();
    auto isWs = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    size_t i = 0;
    while (i < n && isWs(s[i])) ++i;
    if (i >= n || s[i] != '{') return false;

    int depth = 0;
    bool expectKey = false;
    for (; i < n; ++i) {
        const char c = s[i];
        if (isWs(c)) continue;
        if (c == '"') {
            const size_t strStart = i + 1;
            size_t j = strStart;
            while (j < n) {
                if (s[j] == '\\') {
                    j += 2;
                    continue;
                }
                if (s[j] == '"') break;
                ++j;
            }
            if (j >= n) return false;
            const size_t strLen = j - strStart;
            i = j;

            if (depth == 1 && expectKey) {
                expectKey = false;
                size_t k = j + 1;
                while (k < n && isWs(s[k])) ++k;
                if (k < n && s[k] == ':' && strLen == keyLen && s.compare(strStart, strLen, key) == 0) {
                    ++k;
                    while (k < n && isWs(s[k])) ++k;
                    if (k < n) {
                        size_t vEnd = k;
                        if (s[vEnd] == '-') ++vEnd;
                        size_t intDigits = 0;
                        while (vEnd < n && s[vEnd] >= '0' && s[vEnd] <= '9') { ++vEnd; ++intDigits; }
                        if (intDigits > 0) {
                            if (vEnd < n && s[vEnd] == '.') {
                                size_t fracDigits = 0;
                                ++vEnd;
                                while (vEnd < n && s[vEnd] >= '0' && s[vEnd] <= '9') { ++vEnd; ++fracDigits; }
                                if (fracDigits == 0) return false;
                            }
                            if (vEnd < n && (s[vEnd] == 'e' || s[vEnd] == 'E')) {
                                ++vEnd;
                                if (vEnd < n && (s[vEnd] == '+' || s[vEnd] == '-')) ++vEnd;
                                size_t expDigits = 0;
                                while (vEnd < n && s[vEnd] >= '0' && s[vEnd] <= '9') { ++vEnd; ++expDigits; }
                                if (expDigits == 0) return false;
                            }
                            size_t after = vEnd;
                            while (after < n && isWs(s[after])) ++after;
                            if (after < n && (s[after] == ',' || s[after] == '}')) {
                                s.replace(k, vEnd - k, numText);
                                return true;
                            }
                        }
                    }
                    return false;
                }
            }
            continue;
        }
        if (c == '{') {
            ++depth;
            if (depth == 1) expectKey = true;
        } else if (c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            if (depth > 0) --depth;
            expectKey = false;
            if (depth == 0) break;
        } else if (c == ',') {
            if (depth == 1) expectKey = true;
        } else {
            if (depth == 1) expectKey = false;
        }
    }
    return false;
}

// ---------------- 请求 id / 最近动作轨迹（D3，2026-10-29）----------------
// 为什么要 rid：诊断包要能回答"用户此前做了什么"（ROADMAP Q8），而现有日志只有事件、
// 没有"这一次请求"的关联键；前后端同一个码/同一个 id 才能把 UI 报错与后端现场对上。
// 为什么现在还不能写进 diag/event.h：src/diag 由基础代理实现，接口未落地；
// 这里先用进程内自增号（与后端稳定码同一命名空间），diag 就绪后由 diag_new_rid() 接管。
static std::atomic<unsigned long long> g_ridSeq{0};
static std::string rid_new() {
    static const unsigned long long boot =
        (unsigned long long)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    const unsigned long long n = g_ridSeq.fetch_add(1, std::memory_order_relaxed) + 1;
    char b[64];
    std::snprintf(b, sizeof(b), "r-%08llx-%04llu", (unsigned long long)(boot & 0xffffffffull), n);
    return b;
}
static thread_local std::string t_rid;
static const std::string& rid_current() { return t_rid; }
struct RidScope {
    explicit RidScope(const std::string& r) : previous(t_rid) { t_rid = r; }
    ~RidScope() { t_rid = previous; }
    std::string previous;
    RidScope(const RidScope&) = delete;
    RidScope& operator=(const RidScope&) = delete;
};

// 最近动作轨迹：只记"做了什么"，不记查询串（查询串可能含搜索词/签名/key，见脱敏要求）。
struct ActionRec {
    long long ts = 0;
    std::string rid, method, path;
    int status = 0;          // HTTP 语义状态（200 / 400 / 404 / 422 / 500）
    bool ok = true;          // 业务层 {"ok":false} 也算失败（HTTP 200 不代表成功）
    bool dispatchException = false;
    long long ms = 0;
};
static std::mutex          g_actMx;
static std::deque<ActionRec> g_actRing;
static void action_record(const ActionRec& a) {
    std::lock_guard<std::mutex> lk(g_actMx);
    g_actRing.push_back(a);
    while (g_actRing.size() > 200) g_actRing.pop_front();
}
static std::string path_no_query(const std::string& p) {
    const size_t q = p.find('?');
    return q == std::string::npos ? p : p.substr(0, q);
}
static std::string actions_json(size_t limit = 50) {
    std::lock_guard<std::mutex> lk(g_actMx);
    std::ostringstream j;
    j << "[";
    const size_t n = g_actRing.size();
    const size_t start = (n > limit) ? n - limit : 0;
    bool first = true;
    for (size_t i = start; i < n; ++i) {
        const ActionRec& a = g_actRing[i];
        if (!first) j << ",";
        first = false;
        j << "{\"ts\":" << a.ts << ",\"rid\":\"" << jesc(a.rid) << "\""
          << ",\"method\":\"" << jesc(a.method) << "\""
          << ",\"path\":\"" << jesc(a.path) << "\""
          << ",\"status\":" << a.status
          << ",\"ok\":" << (a.ok ? "true" : "false")
          << ",\"exception\":" << (a.dispatchException ? "true" : "false")
          << ",\"ms\":" << a.ms << "}";
    }
    j << "]";
    return j.str();
}

// 诊断/错误文本脱敏：所有"写日志或回给界面"的异常原因都过这一道。
// 为什么要去查询串：feedback_redact.h 的既有规则**不认 URL query**（tests/test_diag_event.cpp
// 的 A 段把这条红基线钉住了），而 HTTP 客户端的异常文本里经常整条 URL 带 access_token/q=。
// 这里只动真正长得像 URL 的片段，不动普通文件路径。
static std::string err_text_redacted(std::string s) {
    s = rta::feedback::redact(std::move(s));
    size_t scan = 0;
    while (true) {
        const size_t h = s.find("http", scan);
        if (h == std::string::npos) break;
        const size_t q = s.find('?', h);
        if (q == std::string::npos) break;
        // 只有当 '?' 前面确实是 http(s):// 结构时才裁剪，避免误伤文件名里的 '?'
        const bool isUrl = (s.compare(h, 7, "http://") == 0) || (s.compare(h, 8, "https://") == 0);
        if (!isUrl) { scan = h + 4; continue; }
        const size_t stop = s.find_first_of(" \t\r\n\"'<>", q);
        const size_t end = (stop == std::string::npos) ? s.size() : stop;
        s.replace(q, end - q, "?<redacted-query>");
        scan = q + 17;
    }
    return s;
}

// ---------------- 体检端点统一错误契约（#17 / B4，2026-10-29）----------------// 修前实测（debug/20261028-02-RLPlayer2核对/evidence/api-cli-results.json）：
//   * 非法 WAV → {"ok":true,"health":{status:"error", 各指标 0}} —— 调用方看 ok 就当成功，
//     把 0 当响度/峰值画出去（默认 0 冒充正常结果）；
//   * 缺参数/文件不存在 → {"ok":false,"error":...} 没有 health —— 与上一条不同构，
//     前端无法用同一套判据区分"没分析"与"分析失败"。
// 现契约（三种结果同构，字段只增不删）：
//   {"ok":<bool>,"usable":<bool>,"code":"<稳定码>","error":"<人话>","health":{...}}
//   ok == usable == (health.status == "ready" || health.status == "incomplete")；
//   失败时 health.status=="error"，
//   指标字段一律为 null（不是 0 —— 0 在 JSON/JS 里是"测出来就是 0"，null 才是"没有结论"）。
//
// ★ U10（2026-11-16）：incomplete 也算"给了指标"。半截文件（正在拷贝/下载）能解码出已有部分，
//   指标（DR/LUFS/真峰/音质）都是**已经存在的那段**的真实测量值 ⟹ ok/usable 必须是 true，
//   否则前端会把"已解码出一半"整块当成分析失败，用户既看不到指标、也看不到黄色提示。
//   代价是调用方要自己看 status/incomplete 才敢说"这是完整文件"——所以 health 里必须带
//   declared_sec / incomplete / note 三键（三种结果同构，字段只增不删）。
// 稳定码取自 src/diag/error_codes.h（未就绪时用同名字面量，落地后逐字一致，见 diag 接线处）。
static long long rlp_epoch_ms() {
    return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}
static std::string health_failure_json(const std::string& code, const std::string& msg,
                                       const rta::analysis::TrackHealth* h = nullptr,
                                       const std::string& rid = std::string()) {
    std::ostringstream j;
    j << "{\"ok\":false,\"usable\":false,\"code\":\"" << jesc(code) << "\""
      << ",\"error\":\"" << jesc(msg) << "\"";
    if (!rid.empty()) j << ",\"rid\":\"" << jesc(rid) << "\"";
    j << ",\"health\":{\"dr_db\":null,\"lufs\":null,\"lra\":null,\"peak_dbfs\":null"
      << ",\"true_peak_dbtp\":null,\"true_peak_available\":false"
      << ",\"dr_available\":false,\"lra_available\":false,\"lufs_available\":false"
      << ",\"lossless_suspected\":false,\"cutoff_hz\":null,\"confidence\":null"
      << ",\"reason\":\"\",\"fake24\":false"
      << ",\"duration_sec\":" << (h ? h->durationSec : 0.0)
      << ",\"fs\":" << (h ? (unsigned long long)h->fs : 0ull)
      << ",\"channels\":" << (h ? h->channels : 0)
      << ",\"bits\":" << (h ? h->bits : 0)
      << ",\"status\":\"error\",\"error\":\"" << jesc(msg) << "\""
      // U10：完整性三键是"三种结果同构"的一部分（失败结果写默认值：未判 / 不是半截 / 无提示）
      << ",\"declared_sec\":0.0,\"incomplete\":false,\"note\":\"\""
      << ",\"analyzed_at_ms\":" << (h && h->analyzedAtMs > 0 ? (long long)h->analyzedAtMs : rlp_epoch_ms())
      << ",\"quality\":{\"available\":false,\"hf_ratio_10k_available\":false,\"side_mid_available\":false}}}";
    return j.str();
}

// 空的 UPnP 设备列表必须给出"为什么 + 怎么办"。
// 2026-10-28 用户反馈「UPnP 搜不到设备」时，界面只有「共发现 0 个渲染器」，
// 分不清是设备没开机、组播被拦，还是本机路由把局域网段交给了虚拟网卡。
// 判据全部来自 UpnpDiscoverDiag（实测字段），不猜。
static std::string upnp_empty_hint(const rta::net::UpnpDiscoverDiag& d) {
    std::string h = "未发现 UPnP/DLNA 渲染器。";
    const bool mcast_dead = (d.multicast_sent == 0 && d.send_failed > 0);
    if (mcast_dead && d.broadcast_sent > 0) {
        h += "本机 SSDP 组播发不出去（常见于「Internet 共享」把同一网段抢成虚拟网桥、代理 TUN "
             "抢占路由，或进程被系统/沙箱限制），已自动改用子网广播探测；如果设备就在隔壁，"
             "请确认它已开机并开启了 DLNA/UPnP 渲染器功能。";
    } else if (mcast_dead) {
        h += "组播和广播都发不出去（见 diag 的失败原因），请检查网络连接与代理设置。";
    } else if (d.replies > 0 && d.describe_failed > 0) {
        h += "收到 " + std::to_string(d.replies) + " 个应答，但抓不到设备描述（" +
             std::to_string(d.describe_failed) + " 个失败）—— 多为本机到设备的路由被虚拟网卡抢走，"
             "或设备描述端口被防火墙拦。";
    } else {
        h += "同网段内没有渲染器应答 M-SEARCH：确认设备已开机、与电脑在同一局域网、"
             "并在设备设置里开启 DLNA/UPnP 渲染器。";
    }
    h += " 也可以直接填设备描述地址（http://IP:端口/）绕过发现。";
    return h;
}

static std::string urlDecode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int a = hex(s[i + 1]), b = hex(s[i + 2]);
            if (a >= 0 && b >= 0) { o += (char)(a * 16 + b); i += 2; continue; }
        }
        if (s[i] == '+') o += ' ';
        else o += s[i];
    }
    return o;
}

// ---------------- F1：严格 UTF-8 校验（逐字节状态机）----------------
// fs::u8path 对非法 UTF-8 字节会抛异常 —— 而本服务对请求异常没有整体兜底，一次
// 编码不对的 file 参数就能把整个进程打崩（2026-10-22 两次复现）。所有把 file/dir
// 交给 fs 路径的端点必须先过这一关。拒绝：续字节错配、截断、过短编码、代理区、>U+10FFFF。
static bool valid_utf8(const std::string& s) {
    const unsigned char* p = (const unsigned char*)s.data();
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = p[i];
        int cont; uint32_t cp;
        if (c < 0x80) { ++i; continue; }                                  // 0xxxxxxx
        else if (c >= 0xC2 && c <= 0xDF) { cont = 1; cp = c & 0x1Fu; }    // 110xxxxx
        else if (c >= 0xE0 && c <= 0xEF) { cont = 2; cp = c & 0x0Fu; }    // 1110xxxx
        else if (c >= 0xF0 && c <= 0xF4) { cont = 3; cp = c & 0x07u; }    // 11110xxx
        else return false;                                                // C0/C1、F5..FF、续字节错位
        if (i + (size_t)cont >= n) return false;                          // 截断
        for (int k = 1; k <= cont; ++k) {
            const unsigned char cc = p[i + (size_t)k];
            if ((cc & 0xC0) != 0x80) return false;                        // 续字节必须 10xxxxxx
            cp = (cp << 6) | (uint32_t)(cc & 0x3Fu);
        }
        if ((cont == 1 && cp < 0x80) || (cont == 2 && cp < 0x800) ||
            (cont == 3 && cp < 0x10000)) return false;                    // 过短编码
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false; // 越界/代理区
        i += (size_t)cont + 1;
    }
    return true;
}

// ==================== 1.1.4 单曲页音频分析：缓存 / 并发 / 取消 ====================
//
// 为什么不是"前端多调几次 /api/track/health"就完事：
//   ① 分析是 CPU 密集（整曲解码 + FFT + 假无损谱），重复分析同一首纯属浪费；
//   ② 自动分析由 400 ms 的状态轮询驱动，切歌/暂停/拖进度都不能触发第二次；
//   ③ 切歌后旧分析必须尽快停下，不能继续占着解码与 FFT 算力（用户明确要求"切歌立即取消"）。
//
// 这里的三条硬约束：
//   * 同一时刻只跑一个分析（g_health_run_mtx）；后到的请求会先取消前一个，再排队；
//   * 缓存键 = 规范化路径 + 强文件身份（mtime/size/ctime_ns/inode/dev），文件内容变了必然 miss；
//   * 缓存只存 status=="ready" 的结果；错误/取消绝不入库，避免把失败当结论反复返回。
// 端点：GET/POST /api/health?file=<绝对路径>[&force=1]；GET /api/anl/stats 看计数。
struct HealthCacheEntry {
    rta::analysis::TrackHealth health;
    rta::analysis::FileIdentity id;
    int64_t cachedAtMs = 0;
};
static std::mutex g_healthCacheMtx;
static std::map<std::string, HealthCacheEntry> g_healthCache;
static std::deque<std::string> g_healthCacheOrder;
static constexpr size_t kHealthCacheMax = 24;

static std::mutex g_healthRunMtx;          // 串行化分析（并发上限 = 1）
static std::mutex g_healthTokenMtx;        // 保护 g_healthToken
static std::shared_ptr<std::atomic<bool>> g_healthToken;   // 当前分析请求的取消标志
static std::atomic<uint64_t> g_healthRuns{0};       // 真正开始跑的分析次数
static std::atomic<uint64_t> g_healthHits{0};       // 内存缓存命中次数
static std::atomic<uint64_t> g_healthCancelled{0};  // 被新请求取消的次数

static std::string health_stats_json() {
    size_t cacheSize = 0;
    {
        std::lock_guard<std::mutex> lk(g_healthCacheMtx);
        cacheSize = g_healthCache.size();
    }
    std::ostringstream j;
    j << "{\"runs\":" << (unsigned long long)g_healthRuns.load()
      << ",\"hits\":" << (unsigned long long)g_healthHits.load()
      << ",\"cancelled\":" << (unsigned long long)g_healthCancelled.load()
      << ",\"cache\":" << (unsigned long long)cacheSize << "}";
    return j.str();
}

// 缓存查询：命中要求强文件身份完全一致。文件改了/换了 inode ⟹ 旧条目立刻丢掉。
static bool health_cache_lookup(const std::string& key, const rta::analysis::FileIdentity& id,
                                rta::analysis::TrackHealth& out) {
    std::lock_guard<std::mutex> lk(g_healthCacheMtx);
    auto it = g_healthCache.find(key);
    if (it == g_healthCache.end()) return false;
    if (!id.valid || !it->second.id.matches(id)) {
        g_healthCache.erase(it);
        return false;
    }
    out = it->second.health;
    return true;
}

static void health_cache_put(const std::string& key, const rta::analysis::TrackHealth& h,
                             const rta::analysis::FileIdentity& id) {
    std::lock_guard<std::mutex> lk(g_healthCacheMtx);
    if (g_healthCache.find(key) == g_healthCache.end()) g_healthCacheOrder.push_back(key);
    HealthCacheEntry e;
    e.health = h;
    e.id = id;
    e.cachedAtMs = rlp_epoch_ms();
    g_healthCache[key] = std::move(e);
    while (g_healthCacheOrder.size() > kHealthCacheMax) {
        const std::string old = g_healthCacheOrder.front();
        g_healthCacheOrder.pop_front();
        g_healthCache.erase(old);
    }
}

// 新请求接管：先把上一个请求的取消标志置真，再给自己发一个新标志。
// 这样即使两个请求同时进来，先跑的那个也会在下一个分块边界退出。
static std::shared_ptr<std::atomic<bool>> health_begin_request() {
    std::lock_guard<std::mutex> lk(g_healthTokenMtx);
    if (g_healthToken) g_healthToken->store(true);
    g_healthToken = std::make_shared<std::atomic<bool>>(false);
    return g_healthToken;
}

// UI 切歌/离开时显式取消：即使新曲目不触发分析（自动分析关闭/网络曲目），也让旧分析尽快停下。
static bool health_cancel_current() {
    std::lock_guard<std::mutex> lk(g_healthTokenMtx);
    if (!g_healthToken) return false;
    const bool was = !g_healthToken->load();
    g_healthToken->store(true);
    return was;
}

// 查询串解析：只取本端点认识的键；file 必须最后 urlDecode（%26 不能当分隔符）。
static void health_parse_query(const std::string& path, std::string* file, bool* force) {
    if (file) file->clear();
    if (force) *force = false;
    const size_t q = path.find('?');
    if (q == std::string::npos) return;
    const std::string qs = path.substr(q + 1);
    size_t start = 0;
    while (start <= qs.size()) {
        const size_t amp = qs.find('&', start);
        const std::string tok = qs.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
        const size_t eq = tok.find('=');
        if (eq != std::string::npos) {
            const std::string k = urlDecode(tok.substr(0, eq));
            const std::string v = urlDecode(tok.substr(eq + 1));
            if (k == "file" && file) *file = v;
            else if (k == "force" && force) *force = (v == "1" || v == "true");
        }
        if (amp == std::string::npos) break;
        start = amp + 1;
    }
}

// /api/health 与 /api/track/health 共用这一份实现（旧的端点名保留，避免破坏既有调用方）。
static std::string handle_health_analysis(const rta::net::HttpRequest& rq, std::string& ct) {
    ct = "application/json; charset=utf-8";
    std::string file;
    bool force = false;
    health_parse_query(rq.path, &file, &force);
    const std::string rid = rid_current();
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsed_ms = [&]() {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    };

    if (file.empty()) {
        rta::net::webui_set_status(400);
        return health_failure_json("decode.read_failed", "未指定文件（需要 ?file=<绝对路径>）", nullptr, rid);
    }
    if (!valid_utf8(file)) {
        rta::net::webui_set_status(400);
        return health_failure_json("decode.read_failed", "路径不是合法 UTF-8，已拒绝", nullptr, rid);
    }
    std::error_code ec;
    if (!fs::exists(fs::u8path(file), ec) || ec) {
        rta::net::webui_set_status(404);
        return health_failure_json("library.path_missing", "文件不存在", nullptr, rid);
    }

    const std::string key = rta::analysis::normalize_path_key(file);
    const rta::analysis::FileIdentity before = rta::analysis::FileIdentity::from_path(file);

    rta::analysis::TrackHealth h;
    if (!force && health_cache_lookup(key, before, h)) {
        g_healthHits.fetch_add(1);
        std::ostringstream j;
        j << "{\"ok\":true,\"usable\":true,\"cached\":true,\"ms\":"
          << (long long)std::llround(elapsed_ms());
        if (!rid.empty()) j << ",\"rid\":\"" << jesc(rid) << "\"";
        j << ",\"stats\":" << health_stats_json()
          << ",\"health\":" << rta::analysis::track_health_json(h) << "}";
        return j.str();
    }

    const auto token = health_begin_request();
    {
        std::unique_lock<std::mutex> runLk(g_healthRunMtx);
        if (token->load()) {
            g_healthCancelled.fetch_add(1);
            rta::net::webui_set_status(409);
            std::ostringstream j;
            j << "{\"ok\":false,\"usable\":false,\"cancelled\":true"
              << ",\"code\":\"analysis.cancelled\",\"error\":\"分析已取消\""
              << ",\"stats\":" << health_stats_json() << "}";
            return j.str();
        }
        g_healthRuns.fetch_add(1);
        rta::analysis::HealthStreamOptions opt;
        opt.cancel = token.get();
        h = rta::analysis::analyze_file(file, opt);
    }

    if (token->load() || h.status == "cancelled") {
        g_healthCancelled.fetch_add(1);
        rta::net::webui_set_status(409);
        std::ostringstream j;
        j << "{\"ok\":false,\"usable\":false,\"cancelled\":true"
          << ",\"code\":\"analysis.cancelled\",\"error\":\"分析已取消（切歌或新请求接管）\""
          << ",\"stats\":" << health_stats_json() << "}";
        return j.str();
    }

    // U10：incomplete 不是失败 —— 它是「解码成功、但容器头声称的时长比实际解码到的明显更长」。
    // 半截文件里的指标是**已存在那段**的真实测量值 ⟹ 走 200 / ok:true / usable:true 照给数，
    // 只有 status / incomplete / declared_sec / note 把"这是半份结论"讲清楚。
    if (h.status != "ready" && h.status != "incomplete") {
        rta::net::webui_set_status(422);
        const std::string why = h.error.empty() ? "分析失败（未给出原因）" : h.error;
        return health_failure_json(h.errorCode.empty() ? "decode.read_failed" : h.errorCode, why, &h, rid);
    }

    if (h.status == "ready") {
        // 分析期间文件被改/被替换：结论对应的是旧内容，不能缓存，也不能冒充新文件的结论。
        const rta::analysis::FileIdentity after = rta::analysis::FileIdentity::from_path(file);
        if (!after.valid || !before.valid || !after.matches(before)) {
            rta::net::webui_set_status(409);
            return health_failure_json("decode.read_changed",
                                       "文件在分析期间发生变化，请等拷贝/下载完成后再试", &h, rid);
        }
        health_cache_put(key, h, after);
    }
    // incomplete **不进任何缓存**（上游 v3.3.11 同口径）：它是"边写边分析"的中间结论，
    // 缓存等于把半份结论固化成这首曲子的体检结果；盘缓存 HealthStore::upsert 本来也只收
    // ready。文件后续拷完 ⟹ 内容/身份变了 ⟹ 下次请求自然重算（重算本来就是对的语义）。

    std::ostringstream j;
    j << "{\"ok\":true,\"usable\":true,\"cached\":false,\"ms\":"
      << (long long)std::llround(elapsed_ms());
    if (!rid.empty()) j << ",\"rid\":\"" << jesc(rid) << "\"";
    j << ",\"stats\":" << health_stats_json()
      << ",\"health\":" << rta::analysis::track_health_json(h) << "}";
    return j.str();
}

// ==================== U2 包2：GET /api/waveform（波形峰值包络 + RMS） ====================
//
// GET /api/waveform?file=<URL 编码的绝对路径>[&bins=512][&cs=<秒>][&ce=<秒>][&force=1]
//   file 缺省 = 当前播放曲（没有在播曲目时 400 waveform.path_missing）
//   bins 默认 512，钳 [16,4096]（返回的 bins / peaks / rms 长度都用钳位后的值）
//   cs/ce 可选：只算 [cs, ce) 这段（CUE 分轨）；缺省 0..duration。duration 是**区间长度**。
//
// 解码：复用体检的流式源（analysis::detail::HealthSource；WAV / DSF / DFF 按块随机读，
//   内存与曲长无关，见 health_stream.h 的由来）。只有流式源判定「这个文件不能安全分块读」
//   时才回退 read_any 整段解码，且解码前必须有尺寸上界（kWaveformMaxWholePcmBytes）；
//   给不出上界或超限一律 waveform.too_large —— 宁可没波形，也不赌进程内存。
// 缓存：进程内 LRU（≤32 条），键 = 规范路径 + FileIdentity(mtime,size) + cs + ce + bins；
//   命中还要求完整强身份 matches()（同 mtime/size 被原地改写也不会拿旧波形冒充新内容）。
//   force=1 跳过读缓存并重算。
// 串行/取消：与 /api/health 同一套风格 —— 同一时刻只算一个（g_wfRunMtx），后到的请求把
//   前一个的取消标志置真，前一个在下一个分块边界退出（409 analysis.cancelled）。
//   计算只发生在 dispatch 线程上，不碰播放线程、不打开音频设备。
//
// 成功：{"ok":true,"cached":<bool>,"file":"<原样回显>","rate":...,"channels":...,
//        "duration":<秒>,"bins":N,"peak":<max>,"peaks":[...],"rms":[...]}
// 稳定错误码（程序判断只看 code，不看中文）：
//   400 waveform.path_missing   参数缺失/非绝对路径/编码非法/不存在
//   422 waveform.decode_failed  解码失败（流式与整段回退都给不出可用样本）
//   413 waveform.too_large      整段解码超上限（拒绝而不是赌）
//   409 analysis.cancelled      被后来的请求取消（与 /api/health 同码）
struct WaveformCacheEntry {
    rta::analysis::WaveformResult w;
    rta::analysis::FileIdentity id;
};
static std::mutex g_wfCacheMtx;
static std::map<std::string, WaveformCacheEntry> g_wfCache;
static std::deque<std::string> g_wfCacheOrder;
static constexpr size_t kWaveformCacheMax = 32;

static std::mutex g_wfRunMtx;                          // 串行化：同一时刻只算一个
static std::mutex g_wfTokenMtx;                        // 保护 g_wfToken
static std::shared_ptr<std::atomic<bool>> g_wfToken;   // 当前请求的取消标志

// 整段回退的硬上限：已解码 PCM（int32 × frames × channels）。DSD/长曲不该走这条路；
// 256 MiB 覆盖常见 10 分钟级有损/无损文件，再大就拒绝（waveform.too_large）。
// 2026-11-16（评审 P0）：上限与「无界 codec 估算」搬进可离线单测的纯逻辑头
//（src/analysis/waveform_limits.h）。这里保留同名常量只是为了不扩散改名。
static constexpr uint64_t kWaveformMaxWholePcmBytes =
    rta::analysis::waveform_limits::kMaxWholePcmBytes;
// 容器头估不出上界（ffprobe 拿不到 duration/rate/channels）时的兜底：文件再大就不试。
static constexpr uint64_t kWaveformMaxUnboundedFileBytes =
    rta::analysis::waveform_limits::kMaxUnboundedFileBytes;

struct WaveformOutcome {
    bool ok = false;
    bool cancelled = false;
    std::string code;
    std::string error;
    rta::analysis::WaveformResult w;
};

// 查询串解析：只取本端点认识的键；file 最后 urlDecode（%26 不能当分隔符）。
static void waveform_parse_query(const std::string& path, std::string* file,
                                 size_t* bins, double* cs, double* ce, bool* force) {
    if (file) file->clear();
    if (bins) *bins = (size_t)rta::analysis::WaveformAccumulator::kDefaultBins;
    if (cs) *cs = 0.0;
    if (ce) *ce = 0.0;
    if (force) *force = false;
    const size_t q = path.find('?');
    if (q == std::string::npos) return;
    const std::string qs = path.substr(q + 1);
    size_t start = 0;
    while (start <= qs.size()) {
        const size_t amp = qs.find('&', start);
        const std::string tok = qs.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
        const size_t eq = tok.find('=');
        if (eq != std::string::npos) {
            const std::string k = urlDecode(tok.substr(0, eq));
            const std::string v = urlDecode(tok.substr(eq + 1));
            if (k == "file" && file) {
                *file = v;
            } else if (k == "bins" && bins) {
                const char* s = v.c_str();
                char* end = nullptr;
                const long long n = std::strtoll(s, &end, 10);
                // 2026-11-16 评审 NIT：必须整串都是数字，否则保持默认（不把 300abc 静默当 300）。
                if (end != s && *end == '\0') {
                    const long long lo = (long long)rta::analysis::WaveformAccumulator::kMinBins;
                    const long long hi = (long long)rta::analysis::WaveformAccumulator::kMaxBins;
                    *bins = (size_t)(n < lo ? lo : (n > hi ? hi : n));
                }
            } else if (k == "cs" && cs) {
                char* end = nullptr;
                const double d = std::strtod(v.c_str(), &end);
                *cs = (end != v.c_str() && d > 0.0 && d < 1e9) ? d : 0.0;
            } else if (k == "ce" && ce) {
                char* end = nullptr;
                const double d = std::strtod(v.c_str(), &end);
                *ce = (end != v.c_str() && d > 0.0 && d < 1e9) ? d : 0.0;
            } else if (k == "force" && force) {
                *force = (v == "1" || v == "true");
            }
        }
        if (amp == std::string::npos) break;
        start = amp + 1;
    }
}

static std::string waveform_cache_key(const std::string& normPath,
                                      const rta::analysis::FileIdentity& id,
                                      size_t bins, double cs, double ce) {
    char b[128];
    std::snprintf(b, sizeof(b), "|%lld|%lld|%zu|%.6f|%.6f",
                  (long long)id.mtime, (long long)id.size, bins, cs, ce);
    return normPath + b;
}

// 把 key 从顺序表里摘掉（identity 失配/被挤掉时**必须**同时清两处：map 与 order 脱钩
// 会让同一个 key 在 order 里出现两份，进而把还活着的条目挤出去）。
static void waveform_cache_order_remove_locked(const std::string& key) {
    for (auto it = g_wfCacheOrder.begin(); it != g_wfCacheOrder.end();) {
        if (*it == key) it = g_wfCacheOrder.erase(it);
        else ++it;
    }
}

// 把 key 挪到表尾（LRU：命中/覆盖都必须刷新顺序）。
static void waveform_cache_order_touch_locked(const std::string& key) {
    waveform_cache_order_remove_locked(key);
    g_wfCacheOrder.push_back(key);
}

static bool waveform_cache_lookup(const std::string& key,
                                  const rta::analysis::FileIdentity& id,
                                  rta::analysis::WaveformResult& out) {
    std::lock_guard<std::mutex> lk(g_wfCacheMtx);
    auto it = g_wfCache.find(key);
    if (it == g_wfCache.end()) return false;
    if (!id.valid || !it->second.id.matches(id)) {
        g_wfCache.erase(it);
        waveform_cache_order_remove_locked(key);   // 2026-11-16：旧实现只 erase map ⟹ order 留旧 key
        return false;
    }
    // 2026-11-16：旧实现命中不 move-to-back ⟹ LRU 顺序与真实访问顺序脱钩。
    waveform_cache_order_touch_locked(key);
    out = it->second.w;
    return true;
}

static void waveform_cache_put(const std::string& key,
                               const rta::analysis::WaveformResult& w,
                               const rta::analysis::FileIdentity& id) {
    std::lock_guard<std::mutex> lk(g_wfCacheMtx);
    WaveformCacheEntry e;
    e.w = w;
    e.id = id;
    g_wfCache[key] = std::move(e);
    // 唯一性由 touch 保证（新 key 直接入表尾，已有 key 先摘再入）。
    waveform_cache_order_touch_locked(key);
    while (g_wfCacheOrder.size() > kWaveformCacheMax) {
        const std::string old = g_wfCacheOrder.front();
        g_wfCacheOrder.pop_front();
        g_wfCache.erase(old);
    }
}

// 新请求接管：先把上一个请求的取消标志置真，再给自己发一个新标志（同 health_begin_request）。
static std::shared_ptr<std::atomic<bool>> waveform_begin_request() {
    std::lock_guard<std::mutex> lk(g_wfTokenMtx);
    if (g_wfToken) g_wfToken->store(true);
    g_wfToken = std::make_shared<std::atomic<bool>>(false);
    return g_wfToken;
}

// 任意分块源 → 波形累加器：源需提供 rate()/channels()/totalFrames()/read(pos,n,AudioBuffer&)。
// 只读 [start, end) 帧；取消只在块边界检查（不会留下半块状态）。
template <class Src>
static bool waveform_drive(Src& src, size_t start, size_t end, size_t bins,
                           std::atomic<bool>* cancel, WaveformOutcome& out) {
    const int ch = src.channels();
    if (ch <= 0) {
        out.code = "waveform.decode_failed";
        out.error = "声道数非法，无法切分波形";
        return false;
    }
    if (end > src.totalFrames()) end = src.totalFrames();
    if (start >= end) {
        // 2026-11-16：空/反向区间是**请求参数错误**（400），不是解码失败（422）。
        out.code = "waveform.bad_range";
        out.error = "CUE 区间为空（cs >= ce，或钳位后 start >= end）";
        return false;
    }
    rta::analysis::WaveformAccumulator acc(end - start, bins, (int)src.rate(), ch);
    std::vector<float> tmp;
    rta::audio::AudioBuffer chunk;
    const size_t step = 65536;   // 与 health_stream 的分块口径一致
    size_t pos = start;
    while (pos < end) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            out.cancelled = true;
            return false;
        }
        // 2026-11-16：长 DSD/长文件的整段抽取会把退出拖住；除请求 token 外也看进程退出标志。
        if (g_shutdown.load(std::memory_order_relaxed)) {
            out.cancelled = true;
            return false;
        }
        const size_t want = std::min(step, end - pos);
        const size_t got = src.read(pos, want, chunk);
        if (got == 0) {
            out.code = "waveform.decode_failed";
            out.error = "流式读取返回 0 帧（文件被移动/截断？）";
            return false;
        }
        tmp.resize(got * (size_t)ch);
        for (size_t i = 0; i < got; ++i)
            for (int c = 0; c < ch; ++c)
                tmp[i * (size_t)ch + (size_t)c] = (float)chunk.sample(i, c);
        if (!acc.addBlock(tmp.data(), got, ch)) {
            out.code = "waveform.decode_failed";
            out.error = "波形累加器拒绝了该块（声道数不一致）";
            return false;
        }
        pos += got;
    }
    out.w = acc.finish();
    out.ok = true;
    return true;
}

// 整段回退路径的块源（只读切片，语义对齐 track_health.h 的 BufferSource）。
class WaveformBufferSource {
public:
    explicit WaveformBufferSource(const rta::audio::AudioBuffer& b) : buf_(b) {}
    uint32_t rate() const { return buf_.rate; }
    int channels() const { return buf_.channels; }
    size_t totalFrames() const { return buf_.frames(); }
    size_t read(size_t pos, size_t n, rta::audio::AudioBuffer& out) {
        const size_t total = buf_.frames();
        if (pos >= total || n == 0) return 0;
        if (n > total - pos) n = total - pos;
        const size_t chn = (size_t)buf_.channels;
        out.rate = buf_.rate; out.channels = buf_.channels; out.bits = buf_.bits; out.isFloat = buf_.isFloat;
        out.raw.assign(buf_.raw.begin() + (long long)(pos * chn),
                       buf_.raw.begin() + (long long)((pos + n) * chn));
        return n;
    }
private:
    const rta::audio::AudioBuffer& buf_;
};

static std::string waveform_bytes_text(uint64_t bytes) {
    char b[64];
    if (bytes >= (1ull << 20))
        std::snprintf(b, sizeof(b), "%.1f MiB", (double)bytes / (1024.0 * 1024.0));
    else
        std::snprintf(b, sizeof(b), "%llu 字节", (unsigned long long)bytes);
    return b;
}

// 解码 + 分 bin。绝不抛异常；失败填 code（稳定码）与 error（人话原因）。
static WaveformOutcome waveform_compute(const std::string& path, size_t bins,
                                        double cs, double ce,
                                        std::atomic<bool>* cancel) {
    WaveformOutcome out;
    const auto cancelled = [&] { return cancel && cancel->load(std::memory_order_relaxed); };
    if (cancelled()) { out.cancelled = true; return out; }
    // 2026-11-16：显式 ce <= cs 在**解码之前**就判成参数错误（400 waveform.bad_range），
    // 别等到解码完/钳位后才报，更别复用 422 decode_failed（那会被当成文件坏了）。
    if (cs > 0.0 && ce > 0.0 && !(ce > cs)) {
        out.code = "waveform.bad_range";
        out.error = "CUE 区间为空（ce <= cs）";
        return out;
    }

    // ---- 1) 有界流式（首选）：WAV / DSF / DFF 按块随机读，内存与曲长无关 ----
    {
        rta::analysis::detail::HealthSource src;
        std::string why;
        if (src.open(path, &why)) {
            const size_t total = src.totalFrames();
            const double rate = (double)src.rate();
            if (total == 0 || !(rate > 0.0)) {
                out.code = "waveform.decode_failed";
                out.error = "文件没有可用的 PCM 帧（帧数或采样率为 0）";
                return out;
            }
            const double dur = (double)total / rate;
            const double startSec = (cs > dur) ? dur : cs;
            const double endSec = (ce > 0.0) ? ((ce > dur) ? dur : ce) : dur;
            if (!(endSec > startSec)) {
                out.code = "waveform.bad_range";
                out.error = "CUE 区间为空（cs >= ce，或钳位后 start >= end）";
                return out;
            }
            size_t start = (size_t)std::llround(startSec * rate);
            size_t end = (size_t)std::llround(endSec * rate);
            if (start > total) start = total;
            if (end > total) end = total;
            waveform_drive(src, start, end, bins, cancel, out);
            return out;
        }
    }

    if (cancelled()) { out.cancelled = true; return out; }

    // ---- 2) 整段回退（read_any）：解码前必须先给出尺寸上界，否则拒绝 ----
    uint64_t fileBytes = 0;
    {
        std::error_code ec;
        const uintmax_t sz = fs::file_size(fs::u8path(path), ec);
        if (!ec) fileBytes = (uint64_t)sz;
    }
    // 原生格式（WAV / DSF / DFF）不走 ffprobe：read_any 的整段缓冲是 int32 × 样本，而每个
    // 样本在文件里至少占 1 字节 ⟹ 4 × 文件字节就是安全上界（DSD 1-bit 流经抽取后更小）。
    // 压缩格式才问 ffprobe 要 rate/channels/duration 来估上界（find_tool 会跑 -version 自检，
    // 尽量只在真正需要的格式上付这个代价）。
    const std::string ext = rta::audio::lowerExt(path);
    const bool native = (ext == ".wav" || ext == ".wave" || ext.empty() ||
                         ext == ".dsf" || ext == ".dff");
    bool bounded = false;
    uint64_t estPcmBytes = 0;
    if (native) {
        bounded = true;
        estPcmBytes = (fileBytes > (~0ull) / 4) ? ~0ull : fileBytes * 4;
    } else {
        const rta::audio::MediaInfo mi = rta::audio::probe_media(path);
        bounded = mi.sampleRate > 0 && mi.channels > 0 && mi.duration > 0.0 && mi.duration < 1e9;
        if (bounded) {
            const double est = mi.duration * (double)mi.sampleRate * (double)mi.channels * 4.0;
            estPcmBytes = (est >= 1.8e19) ? ~0ull : (uint64_t)est;
        } else {
            // 2026-11-16（评审 P0）：探测失败时旧实现只看文件字节数（≤32 MiB 就试），
            // 而 32 MiB 的压缩文件可以解出 ~281 MB PCM ⟹ 内存上限当时是**事后判据**。
            // 现在按 codec 估算最坏 PCM（waveform_limits::unbounded_est_pcm_bytes）：
            // 估算超 256 MiB 就直接 413，连尝试都不做。
            estPcmBytes = rta::analysis::waveform_limits::unbounded_est_pcm_bytes(fileBytes, ext);
        }
    }
    if (rta::analysis::waveform_limits::whole_decode_too_large(bounded, fileBytes, estPcmBytes)) {
        out.code = "waveform.too_large";
        out.error = bounded
            ? ("整段解码预计需要 " + waveform_bytes_text(estPcmBytes) + " PCM，超过上限 " +
               waveform_bytes_text(kWaveformMaxWholePcmBytes) + "（该格式不支持流式分块读）")
            : ("探测不到容器时长/采样率/声道数：文件 " + waveform_bytes_text(fileBytes) +
               " 按 codec 估算约需 " + waveform_bytes_text(estPcmBytes) + " PCM" +
               (fileBytes > kWaveformMaxUnboundedFileBytes
                    ? ("，且超过兜底上限 " + waveform_bytes_text(kWaveformMaxUnboundedFileBytes))
                    : std::string()) +
               "（超过上限 " + waveform_bytes_text(kWaveformMaxWholePcmBytes) +
               "，无法在解码前给出可靠的内存上界）");
        return out;
    }

    if (cancelled()) { out.cancelled = true; return out; }
    rta::audio::AudioBuffer buf;
    try {
        rta::audio::AudioLoadCancellationScope decodeCancel(cancel ? cancel : &g_shutdown);
        buf = rta::audio::read_any(path, nullptr);
    } catch (const rta::audio::DecodeFailure& e) {
        if (cancelled()) { out.cancelled = true; return out; }
        out.code = "waveform.decode_failed";
        out.error = std::string("解码失败：") + e.what();
        return out;
    } catch (const std::bad_alloc&) {
        if (cancelled()) { out.cancelled = true; return out; }
        out.code = "waveform.too_large";
        out.error = "整段解码时内存不足（已超过上限）";
        return out;
    } catch (const std::exception& e) {
        if (cancelled()) { out.cancelled = true; return out; }
        // 2026-11-16（评审 P0）：audio_loader 把 bad_alloc 包成 runtime_error（「解码阶段异常:
        // std::bad_alloc…」）⟹ 旧实现落进 422 decode_failed。内存不足必须算 413 too_large，
        // 否则调用方/用户会以为「文件坏了、重试或换个文件就好」。
        const std::string what = e.what();
        if (what.find("bad_alloc") != std::string::npos ||
            what.find("无法为对象分配内存") != std::string::npos) {
            out.code = "waveform.too_large";
            out.error = "整段解码时内存不足（按上限应提前拒绝）：" + what;
            return out;
        }
        out.code = "waveform.decode_failed";
        out.error = std::string("解码失败：") + what;
        return out;
    } catch (...) {
        out.code = "waveform.decode_failed";
        out.error = "解码失败（未知异常）";
        return out;
    }
    const uint64_t pcmBytes = (uint64_t)buf.raw.size() * sizeof(int32_t);
    if (pcmBytes > kWaveformMaxWholePcmBytes) {
        out.code = "waveform.too_large";
        out.error = "整段解码得到 " + waveform_bytes_text(pcmBytes) + " PCM，超过上限 " +
                    waveform_bytes_text(kWaveformMaxWholePcmBytes);
        return out;
    }
    if (buf.frames() == 0 || buf.rate == 0 || buf.channels <= 0) {
        out.code = "waveform.decode_failed";
        out.error = "解码后没有可用样本（帧数、声道数或采样率为 0）";
        return out;
    }
    const double dur = (double)buf.frames() / (double)buf.rate;
    const double startSec = (cs > dur) ? dur : cs;
    const double endSec = (ce > 0.0) ? ((ce > dur) ? dur : ce) : dur;
    if (!(endSec > startSec)) {
        out.code = "waveform.decode_failed";
        out.error = "CUE 区间为空（cs >= ce）";
        return out;
    }
    size_t start = (size_t)std::llround(startSec * (double)buf.rate);
    size_t end = (size_t)std::llround(endSec * (double)buf.rate);
    if (start > buf.frames()) start = buf.frames();
    if (end > buf.frames()) end = buf.frames();
    WaveformBufferSource src(buf);
    waveform_drive(src, start, end, bins, cancel, out);
    return out;
}

static std::string waveform_fail_json(int status, const std::string& code, const std::string& msg) {
    rta::net::webui_set_status(status);
    std::ostringstream j;
    j << "{\"ok\":false,\"code\":\"" << jesc(code) << "\",\"error\":\"" << jesc(msg) << "\"}";
    return j.str();
}

static std::string waveform_float_text(double v) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.6f", v);
    return b;
}

static std::string waveform_json(const std::string& file,
                                 const rta::analysis::WaveformResult& w, bool cached) {
    std::ostringstream j;
    j << "{\"ok\":true,\"cached\":" << (cached ? "true" : "false")
      << ",\"file\":\"" << jesc(file) << "\""
      << ",\"rate\":" << w.sampleRate
      << ",\"channels\":" << w.channels
      << ",\"duration\":" << waveform_float_text(w.durationSec)
      << ",\"bins\":" << w.bins
      << ",\"peak\":" << waveform_float_text((double)w.maxPeak)
      << ",\"peaks\":[";
    for (size_t i = 0; i < w.peaks.size(); ++i) {
        if (i) j << ",";
        j << waveform_float_text((double)w.peaks[i]);
    }
    j << "],\"rms\":[";
    for (size_t i = 0; i < w.rms.size(); ++i) {
        if (i) j << ",";
        j << waveform_float_text((double)w.rms[i]);
    }
    j << "]}";
    return j.str();
}

// GET /api/waveform 的实现（路由在 handle() 的 /api/health 之后）。
static std::string handle_waveform_api(const rta::net::HttpRequest& rq, std::string& ct) {
    ct = "application/json; charset=utf-8";
    std::string file;
    size_t bins = (size_t)rta::analysis::WaveformAccumulator::kDefaultBins;
    double cs = 0.0, ce = 0.0;
    bool force = false;
    waveform_parse_query(rq.path, &file, &bins, &cs, &ce, &force);

    // 缺省取当前播放曲（与 /api/status 同源：ps.current 优先，其次最近一次播放参数）。
    if (file.empty()) {
        {
            std::lock_guard<std::mutex> lk(g_ps.mtx);
            file = g_ps.current;
        }
        if (file.empty()) file = params_snapshot().file;
    }
    if (file.empty())
        return waveform_fail_json(400, "waveform.path_missing",
                                  "未指定文件（需要 ?file=<绝对路径>），且当前没有正在播放的曲目");
    if (!valid_utf8(file))
        return waveform_fail_json(400, "waveform.path_missing", "路径不是合法 UTF-8，已拒绝");
    fs::path p;
    try {
        p = fs::u8path(file);
    } catch (...) {
        return waveform_fail_json(400, "waveform.path_missing", "路径无法解析");
    }
    if (!p.is_absolute())
        return waveform_fail_json(400, "waveform.path_missing", "只接受绝对路径");
    std::error_code ec;
    if (!fs::is_regular_file(p, ec) || ec)
        return waveform_fail_json(400, "waveform.path_missing", "文件不存在或不是普通文件");

    const rta::analysis::FileIdentity before = rta::analysis::FileIdentity::from_path(file);
    const std::string key = waveform_cache_key(rta::analysis::normalize_path_key(file),
                                               before, bins, cs, ce);

    rta::analysis::WaveformResult cachedW;
    if (!force && waveform_cache_lookup(key, before, cachedW))
        return waveform_json(file, cachedW, true);

    const auto token = waveform_begin_request();
    WaveformOutcome oc;
    {
        std::unique_lock<std::mutex> runLk(g_wfRunMtx);   // 同一时刻只算一个
        if (token->load()) {
            oc.cancelled = true;
        } else {
            oc = waveform_compute(file, bins, cs, ce, token.get());
        }
    }
    if (token->load() || oc.cancelled)
        return waveform_fail_json(409, "analysis.cancelled", "波形分析已取消（新请求接管）");
    if (!oc.ok)
        return waveform_fail_json(oc.code == "waveform.too_large" ? 413
                                  : (oc.code == "waveform.bad_range" ? 400 : 422),
                                  oc.code, oc.error);

    // 分析期间文件被改写：结论对应哪份内容说不清 ⟹ 不入缓存（仍把结果回给调用方）。
    const rta::analysis::FileIdentity after = rta::analysis::FileIdentity::from_path(file);
    if (after.valid && before.valid && after.matches(before))
        waveform_cache_put(key, oc.w, after);
    return waveform_json(file, oc.w, false);
}


// F6：非法 UTF-8 字节替换为 U+FFFD（替换符）。playback.log 里可能出现旧版本写入或
// 外部工具追加的非 UTF-8 字节，直接塞进 JSON 会被浏览器当乱码。
static std::string utf8_sanitize(const std::string& s) {
    static const char kRepl[] = "\xEF\xBF\xBD";                            // U+FFFD
    std::string o; o.reserve(s.size() + 16);
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { o += (char)c; ++i; continue; }
        int cont; uint32_t cp;
        if      (c >= 0xC2 && c <= 0xDF) { cont = 1; cp = c & 0x1Fu; }
        else if (c >= 0xE0 && c <= 0xEF) { cont = 2; cp = c & 0x0Fu; }
        else if (c >= 0xF0 && c <= 0xF4) { cont = 3; cp = c & 0x07u; }
        else { o += kRepl; ++i; continue; }
        bool ok = (i + (size_t)cont < n);
        if (ok) {
            for (int k = 1; k <= cont; ++k) {
                const unsigned char cc = (unsigned char)s[i + (size_t)k];
                if ((cc & 0xC0) != 0x80) { ok = false; break; }
                cp = (cp << 6) | (uint32_t)(cc & 0x3Fu);
            }
        }
        if (ok && cp <= 0x10FFFF && (cp < 0xD800 || cp > 0xDFFF) &&
            !((cont == 1 && cp < 0x80) || (cont == 2 && cp < 0x800) || (cont == 3 && cp < 0x10000))) {
            o.append(s, i, (size_t)cont + 1);                              // 合法序列原样保留
            i += (size_t)cont + 1;
        } else {
            o += kRepl; ++i;                                               // 坏起点换 U+FFFD，只前进 1 字节
        }
    }
    return o;
}

// 解析 "k=v&k=v"（**只解析 body**，不读 conf）
// 2026-10-27（L-2 重构）：原来把"conf 兜底"直接缝在这个函数尾部，导致**所有**调用方都被兜底，
// 其中包括 /api/repeat —— 它复用 `rate` 字段传循环模式，于是 conf 里的 rate=96000 会把它算成
// 非法值判 0，把用户的循环设置静默清掉（实测复现过）。现在 conf 兜底拆成下面独立的
// apply_conf_defaults_for_play()，只由真正"开始播放"的路径调用。
struct DsdSettingValue {
    int level = -1;
    bool native = false;
    bool dop = false;
};

// Legacy Web/UI values and numeric API values share one strict parser.
static DsdSettingValue parse_dsd_setting(std::string value) {
    DsdSettingValue out;
    for (char& c : value) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (value.rfind("native", 0) == 0) { out.native = true; value.erase(0, 6); }
    else if (value.rfind("nat", 0) == 0) { out.native = true; value.erase(0, 3); }
    else if (value.rfind("dop", 0) == 0) { out.dop = true; value.erase(0, 3); }
    if (value.empty() && !out.native && !out.dop) value = "0";
    for (int level : {0, 64, 128, 256, 512}) {
        if (value == std::to_string(level)) { out.level = level; break; }
    }
    return out;
}

static PlayParams parseForm(const std::string& body, std::set<std::string>* seenOut = nullptr) {
    PlayParams p;
    std::istringstream is(body);
    std::string tok;
    std::set<std::string> seen;
    bool packedNative = false;
    while (std::getline(is, tok, '&')) {
        const size_t e = tok.find('=');
        if (e == std::string::npos) continue;
        const std::string k = urlDecode(tok.substr(0, e));
        const std::string v = urlDecode(tok.substr(e + 1));
        seen.insert(k);
        if      (k == "file")     p.file = v;
        else if (k == "filter")   p.filter = v;
        else if (k == "filterNx") p.filterNx = v;
        else if (k == "shaper")   p.shaper = v;
        else if (k == "rate")     p.rate = v;
        // U5：PCM 采样率族策略（设置页显式键；/api/settings 白名单同名；非法值由读取侧回落 Prefer）
        else if (k == "rateFamilyPolicy") p.rateFamilyPolicy = v;
        else if (k == "volume")   {
            double vv = 0.0;
            if (parse_num_strict(v, vv)) p.volume = std::clamp(vv, -120.0, 20.0);
        }
        else if (k == "hogexcl")  p.hogExclusive = (v == "1" || v == "true");
        else if (k == "gpu")      p.gpu = (v == "1");
        else if (k == "isp")      p.isp = (v == "1");
        else if (k == "twostage") p.twoStage = (v == "1");
        else if (k == "dsd") {
            const auto dsd = parse_dsd_setting(v);
            p.dsd = dsd.level;
            packedNative = dsd.native;
        }
        else if (k == "modorder") p.modOrder = atoi(v.c_str());
        else if (k == "modfamily") p.modFamily = v;
        else if (k == "oobgain")   p.oobGain = atof(v.c_str());
        else if (k == "ahmbits")   p.ahmBits = atoi(v.c_str());
        else if (k == "gpuvendor") p.gpuVendor = v;
        else if (k == "dsdnative") p.dsdNative = (v == "1");
        else if (k == "directsdm") p.directSdm = (v == "1");
        else if (k == "dsdkind")  p.dsdKind = v;
        else if (k == "dsdconv")  p.dsdConv = v;
        else if (k == "dsd2stage") p.dsd2Stage = (v == "1" || v == "true");
        else if (k == "loudness") p.loudness = (v == "1");
        else if (k == "buffer")   p.bufferMs = std::max(10, atoi(v.c_str()));
        else if (k == "device")   p.device = v;
        else if (k == "bits")     p.bits = atoi(v.c_str());
        else if (k == "taps")     p.taps = atoi(v.c_str());
        else if (k == "mintapsperinput") p.minTapsPerInput = atoi(v.c_str());
        else if (k == "atten")    p.atten = atof(v.c_str());
        else if (k == "transition") p.transition = atof(v.c_str());
        else if (k == "phase")    p.phase = v;
        else if (k == "modcut")   p.modCutoff = atof(v.c_str());
        else if (k == "moddith")  p.modDither = atof(v.c_str());
        else if (k == "ir")       p.convIr = v;
        else if (k == "eq")       p.eqFile = v;
        else if (k == "irgpu")    p.convGpu = (v == "1");
        else if (k == "ramp")     p.volRamp = atof(v.c_str());
        else if (k == "sdmfilt")   p.sdmFilter = v;
        else if (k == "sdmfiltnx") p.sdmFilterNx = v;
        else if (k == "backend") p.backend = normalize_backend_id(v);
        else if (k == "naahost") p.naaHost = v;
        else if (k == "upnpdev")  p.upnpDev = v;
        else if (k == "channels") p.outChannels = atoi(v.c_str());
        else if (k == "trim") {
            std::istringstream ts(v);
            std::string tv;
            for (int i = 0; i < 8 && std::getline(ts, tv, ','); ++i) p.trim[i] = atof(tv.c_str());
        }
        else if (k == "inbackend") p.inBackend = v;
        else if (k == "indev")    p.inDevice = v;
        else if (k == "inoffset") p.inOffset = atoi(v.c_str());
        else if (k == "inbuf")    p.inBufferMs = std::max(10, atoi(v.c_str()));
        else if (k == "inmon")    p.inMonitor = (v == "1");
        else if (k == "srcbits") p.srcBits = atoi(v.c_str());
        // ReplayGain / Album Gain
        else if (k == "rgmode" || k == "rg_mode" || k == "rg.mode" || k == "rg") p.rgMode = v;
        else if (k == "rgpreamp" || k == "rg_preamp" || k == "rg.preamp" || k == "preamp") p.rgPreamp = atof(v.c_str());
        else if (k == "rgpreventclip" || k == "rgpreventclipping" || k == "rg_preventclipping" || k == "rg.preventclipping" || k == "rg.preventClipping")
            p.rgPreventClip = (v == "1" || v == "true");
        // CUE 分轨区间（秒，浮点）。同时支持 cue_start/cue_end 与 cs/ce；
        // 不带或空串 ⟹ 整首（-1）；非空则必须为有限数且 >=0（或显式哨兵 -1）。
        else if (k == "cue_start" || k == "cs") {
            if (v.empty()) {
                p.cueStart = -1.0;
                p.cueStartInvalid = false;
            } else {
                double cv = -1.0;
                if (parse_num_strict(v, cv) && (cv >= 0.0 || cv == -1.0)) {
                    p.cueStart = cv;
                    p.cueStartInvalid = false;
                } else {
                    p.cueStart = -1.0;
                    p.cueStartInvalid = true;
                }
            }
        }
        else if (k == "cue_end" || k == "ce") {
            if (v.empty()) {
                p.cueEnd = -1.0;
                p.cueEndInvalid = false;
            } else {
                double cv = -1.0;
                if (parse_num_strict(v, cv) && (cv >= 0.0 || cv == -1.0)) {
                    p.cueEnd = cv;
                    p.cueEndInvalid = false;
                } else {
                    p.cueEnd = -1.0;
                    p.cueEndInvalid = true;
                }
            }
        }
        else if (k == "index") {
            if (v.empty()) {
                p.hasIndex = false;
                p.indexValid = false;
                p.queueIndex = 0;
            } else {
                size_t qi = 0;
                p.hasIndex = true;
                p.indexValid = parse_size_strict(v, qi);
                p.queueIndex = p.indexValid ? qi : 0;
            }
        }
        else if (k == "rid")     p.remoteId = v;
        else if (k == "rsuffix") p.remoteSuffix = v;
        else if (k == "rtitle")  p.remoteTitle = v;
    }
    // 把"body 里确实出现过的键"交回调用方，供 apply_conf_defaults_for_play 判断哪些该兜底。
    if (seenOut) *seenOut = seen;
    p.dsdNative = p.dsdNative || packedNative;
    return p;
}

// L-2：对 body 中未出现的**播放偏好**从 rlplayer-settings.conf 兜底。
//
// 为什么单独成函数，而不是缝在 parseForm 末尾：
//   parseForm 有 4 个调用方（/api/play、/api/add、/api/lib/play、/api/repeat），
//   其中 /api/repeat 复用的是 `rate` 字段来传循环模式（0/1/2）。
//   兜底一旦无差别生效，conf 里的 rate=96000 就会被 atoi 成 96000 > 2 判非法 → 归 0，
//   用户的"循环列表/单曲"被静默清成"不循环"（已实测复现）。
//   ⟹ 兜底只属于"真的要把参数用于播放"的路径，不能属于"解析表单"这个公共动作。
//
// 严格绝缘（这些键**永不**从 conf 兜底，否则会串烧队列 / CUE / 远程曲目）：
//   file, cue_start, cue_end, cs, ce, index, rid, rsuffix, rtitle, initialSeekFrac, srcbits, dsdnative
static PlayParams apply_conf_defaults_for_play(const PlayParams& in, const std::set<std::string>& seen) {
    PlayParams p = in;
    // 2026-11-16：把「文件缺失」与「键缺失」区分开。以前两者都是同一个空 map ⟹ 写盘窗口
    // 里读到空 conf 时，volume/backend 会回落到 PlayParams 的裸默认 0.0 dB / coreaudio
    //（历史「0 dB 直接出声」那类事故的路径）。现在：
    //   * 文件读不到但有 last-good ⟹ load_conf_map 返回 last-good（不会空）；
    //   * 真的没有任何可用值（首启）⟹ 安全档位（volume/backend）沿用进程内最近一次参数，
    //     绝不凭空造出一个 0 dB 的默认。
    ConfFileState confState = ConfFileState::Missing;
    const auto conf = load_conf_map(&confState);
    auto getConf = [&](const std::string& key) -> std::string {
        auto it = conf.find(key);
        return it != conf.end() ? it->second : std::string();
    };
    auto hasConf = [&](const std::string& key) -> bool {
        return conf.find(key) != conf.end();
    };
    if (conf.empty()) {
        // 没有可用 conf（首启或文件刚被清空）：沿用进程内最近一次播放参数，而不是裸默认。
        const PlayParams prev = params_snapshot();
        if (seen.find("volume") == seen.end()) p.volume = prev.volume;
        if (seen.find("backend") == seen.end() && !prev.backend.empty()) p.backend = prev.backend;
        dlog(std::string("CONF_UNAVAILABLE state=") +
             (confState == ConfFileState::Missing ? "missing" : "empty") +
             " volume=" + std::to_string(p.volume) + " backend=" + p.backend);
    }

    if (seen.find("rate") == seen.end() && hasConf("rate")) {
        p.rate = getConf("rate");
    }
    // U5：采样率族策略的 conf 兜底（落盘值非法时由 parse_rate_family_policy 回落 Prefer，
    // 与 Windows 上游「invalid persisted input never enables cross-family fallback」一致）。
    if (seen.find("rateFamilyPolicy") == seen.end() && hasConf("rateFamilyPolicy")) {
        p.rateFamilyPolicy = getConf("rateFamilyPolicy");
    }
    if (seen.find("filter") == seen.end() && hasConf("filter")) {
        p.filter = getConf("filter");
    }
    if (seen.find("filterNx") == seen.end() && hasConf("filterNx")) {
        p.filterNx = getConf("filterNx");
    }
    if (seen.find("shaper") == seen.end() && hasConf("shaper")) {
        p.shaper = getConf("shaper");
    }
    if (seen.find("twostage") == seen.end() && hasConf("twostage")) {
        p.twoStage = (getConf("twostage") == "1" || getConf("twostage") == "true");
    }
    if (seen.find("isp") == seen.end() && hasConf("isp")) {
        p.isp = (getConf("isp") == "1" || getConf("isp") == "true");
    }
    if (seen.find("dsd") == seen.end() && hasConf("dsd")) {
        const auto dsd = parse_dsd_setting(getConf("dsd"));
        p.dsd = dsd.level;
        p.dsdNative = p.dsdNative || dsd.native;
    }
    if (seen.find("directsdm") == seen.end() && hasConf("directsdm")) {
        p.directSdm = (getConf("directsdm") == "1");
    }
    if (seen.find("modorder") == seen.end() && hasConf("modorder")) {
        p.modOrder = atoi(getConf("modorder").c_str());
    }
    if (seen.find("modfamily") == seen.end() && hasConf("modfamily")) {
        p.modFamily = getConf("modfamily");
    }
    if (seen.find("buffer") == seen.end() && hasConf("buffer")) {
        p.bufferMs = std::max(10, atoi(getConf("buffer").c_str()));
    }
    if (seen.find("device") == seen.end() && hasConf("device")) {
        p.device = getConf("device");
    }
    if (seen.find("bits") == seen.end() && hasConf("bits")) {
        p.bits = atoi(getConf("bits").c_str());
    }
    if (seen.find("taps") == seen.end() && hasConf("taps")) {
        p.taps = atoi(getConf("taps").c_str());
    }
    if (seen.find("mintapsperinput") == seen.end() && hasConf("mintapsperinput")) {
        p.minTapsPerInput = atoi(getConf("mintapsperinput").c_str());
    }
    if (seen.find("atten") == seen.end() && hasConf("atten")) {
        p.atten = atof(getConf("atten").c_str());
    }
    if (seen.find("transition") == seen.end() && hasConf("transition")) {
        p.transition = atof(getConf("transition").c_str());
    }
    if (seen.find("phase") == seen.end() && hasConf("phase")) {
        p.phase = getConf("phase");
    }
    if (seen.find("modcut") == seen.end() && hasConf("modcut")) {
        p.modCutoff = atof(getConf("modcut").c_str());
    }
    if (seen.find("moddith") == seen.end() && hasConf("moddith")) {
        p.modDither = atof(getConf("moddith").c_str());
    }
    if (seen.find("oobgain") == seen.end() && hasConf("oobgain")) {
        p.oobGain = atof(getConf("oobgain").c_str());
    }
    if (seen.find("ahmbits") == seen.end() && hasConf("ahmbits")) {
        p.ahmBits = atoi(getConf("ahmbits").c_str());
    }
    if (seen.find("ir") == seen.end() && hasConf("ir")) {
        p.convIr = getConf("ir");
    }
    if (seen.find("eq") == seen.end() && hasConf("eq")) {
        p.eqFile = getConf("eq");
    }
    if (seen.find("irgpu") == seen.end() && hasConf("irgpu")) {
        p.convGpu = (getConf("irgpu") == "1");
    }
    if (seen.find("ramp") == seen.end() && hasConf("ramp")) {
        p.volRamp = atof(getConf("ramp").c_str());
    }
    if (seen.find("hogexcl") == seen.end() && hasConf("hogexcl")) {
        p.hogExclusive = (getConf("hogexcl") == "1" || getConf("hogexcl") == "true");
    }
    if (seen.find("gpuvendor") == seen.end() && hasConf("gpuvendor")) {
        p.gpuVendor = getConf("gpuvendor");
    }
    if (seen.find("sdmfilt") == seen.end() && hasConf("sdmfilt")) {
        p.sdmFilter = getConf("sdmfilt");
    }
    if (seen.find("sdmfiltnx") == seen.end() && hasConf("sdmfiltnx")) {
        p.sdmFilterNx = getConf("sdmfiltnx");
    }
    if (seen.find("dsdkind") == seen.end() && hasConf("dsdkind")) {
        p.dsdKind = getConf("dsdkind");
    }
    if (seen.find("dsdconv") == seen.end() && hasConf("dsdconv")) {
        p.dsdConv = getConf("dsdconv");
    }
    if (seen.find("dsd2stage") == seen.end() && hasConf("dsd2stage")) {
        p.dsd2Stage = (getConf("dsd2stage") == "1" || getConf("dsd2stage") == "true");
    }
    if (seen.find("channels") == seen.end() && hasConf("channels")) {
        p.outChannels = atoi(getConf("channels").c_str());
    }
    if (seen.find("backend") == seen.end() && hasConf("backend")) {
        p.backend = normalize_backend_id(getConf("backend"));
    }
    if (seen.find("naahost") == seen.end() && hasConf("naahost")) {
        p.naaHost = getConf("naahost");
    }
    if (seen.find("upnpdev") == seen.end() && hasConf("upnpdev")) {
        p.upnpDev = getConf("upnpdev");
    }
    if (seen.find("trim") == seen.end() && hasConf("trim")) {
        std::istringstream ts(getConf("trim"));
        std::string tv;
        for (int i = 0; i < 8 && std::getline(ts, tv, ','); ++i) {
            p.trim[i] = atof(tv.c_str());
        }
    }
    if (seen.find("volume") == seen.end() && hasConf("volume")) {
        double vv = 0.0;
        if (parse_num_strict(getConf("volume"), vv)) {
            p.volume = std::clamp(vv, -120.0, 20.0);
        } else {
            p.volume = -60.0;
        }
    }
    if (seen.find("loudness") == seen.end() && hasConf("loudness")) {
        p.loudness = (getConf("loudness") == "1");
    }
    if (seen.find("rgmode") == seen.end() && seen.find("rg_mode") == seen.end() &&
        seen.find("rg.mode") == seen.end() && seen.find("rg") == seen.end()) {
        if (hasConf("rg.mode")) p.rgMode = getConf("rg.mode");
        else if (hasConf("rg_mode")) p.rgMode = getConf("rg_mode");
        else if (hasConf("rgmode")) p.rgMode = getConf("rgmode");
        else if (hasConf("rg")) p.rgMode = getConf("rg");
    }
    if (seen.find("rgpreamp") == seen.end() && seen.find("rg_preamp") == seen.end() &&
        seen.find("rg.preamp") == seen.end() && seen.find("preamp") == seen.end()) {
        if (hasConf("rg.preamp")) p.rgPreamp = atof(getConf("rg.preamp").c_str());
        else if (hasConf("rg_preamp")) p.rgPreamp = atof(getConf("rg_preamp").c_str());
        else if (hasConf("rgpreamp")) p.rgPreamp = atof(getConf("rgpreamp").c_str());
        else if (hasConf("preamp")) p.rgPreamp = atof(getConf("preamp").c_str());
    }
    if (seen.find("rgpreventclip") == seen.end() && seen.find("rgpreventclipping") == seen.end() &&
        seen.find("rg_preventclipping") == seen.end() && seen.find("rg.preventclipping") == seen.end() &&
        seen.find("rg.preventClipping") == seen.end()) {
        if (hasConf("rg.preventClipping")) p.rgPreventClip = (getConf("rg.preventClipping") == "1" || getConf("rg.preventClipping") == "true");
        else if (hasConf("rg.preventclipping")) p.rgPreventClip = (getConf("rg.preventclipping") == "1" || getConf("rg.preventclipping") == "true");
        else if (hasConf("rg_preventclipping")) p.rgPreventClip = (getConf("rg_preventclipping") == "1" || getConf("rg_preventclipping") == "true");
        else if (hasConf("rgpreventclip")) p.rgPreventClip = (getConf("rgpreventclip") == "1" || getConf("rgpreventclip") == "true");
    }

    return p;
}

static PlayParams build_params_from_conf_snapshot(const PlayParams& sessionCur) {
    PlayParams cleanBase;
    cleanBase.file            = sessionCur.file;
    cleanBase.cueStart        = sessionCur.cueStart;
    cleanBase.cueEnd          = sessionCur.cueEnd;
    cleanBase.cueStartInvalid = sessionCur.cueStartInvalid;
    cleanBase.cueEndInvalid   = sessionCur.cueEndInvalid;
    cleanBase.hasIndex        = sessionCur.hasIndex;
    cleanBase.indexValid      = sessionCur.indexValid;
    cleanBase.queueIndex      = sessionCur.queueIndex;
    cleanBase.remoteId        = sessionCur.remoteId;
    cleanBase.remoteSuffix    = sessionCur.remoteSuffix;
    cleanBase.remoteTitle     = sessionCur.remoteTitle;
    cleanBase.initialSeekFrac = -1.0;
    cleanBase.srcBits         = sessionCur.srcBits;
    cleanBase.backend         = sessionCur.backend;
    cleanBase.volume          = sessionCur.volume;
    cleanBase.inBackend       = sessionCur.inBackend;
    cleanBase.inDevice        = sessionCur.inDevice;
    cleanBase.inOffset        = sessionCur.inOffset;
    cleanBase.inBufferMs      = sessionCur.inBufferMs;
    cleanBase.inMonitor       = sessionCur.inMonitor;
    std::set<std::string> none;
    PlayParams p = apply_conf_defaults_for_play(cleanBase, none);
    if (!p.gpuVendor.empty()) p.gpuVendor = rta::dsp::normalize_gpu_vendor(p.gpuVendor);
    return p;
}

// CUE 分轨区间在日志/信号链里的统一写法（"4.000..8.000" / "4.000..end"）。
// 单独抽出来是因为 START / END / PLAY 三处都要写同一个东西 —— 三处各写一遍迟早写成三种格式。
static std::string cue_range_text(double cs, double ce) {
    char b[96];
    if (ce < 0.0) std::snprintf(b, sizeof(b), "%.3f..end", cs);
    else          std::snprintf(b, sizeof(b), "%.3f..%.3f", cs, ce);
    return std::string(b);
}

static void recent_add(const std::string& file, const std::string& title,
                       const std::string& artist, const std::string& album);

// ---------------- 输出后端 ----------------
// OutSink 接口与渲染主循环已迁至 src/audio/render_loop.h（测试与 rtaweb 共用同一份，
// RENDERFAIL 回归测试用 mock sink 真跑同一循环）。这里只放各后端的实现。

static SinkOpenOpts sink_opts(const PlayParams& p) {
    SinkOpenOpts o;
    o.device = p.device;
    o.naaHost = p.naaHost;
    o.bufferMs = p.bufferMs;
    return o;
}

// 播放器 exe 目录下的文件路径（定义在本文件后面；WasapiSink 的学习缓存要用，先声明）。
static std::string path_in_exe_dir(const char* name);
static bool ui_lang_en();


// ---------------- CoreAudio 输出后端（macOS）----------------
// 包装 platform::CoreAudioOutput（PLATFORM.md §13.9 真机实测 16/24/32 bit 0 LSB）。
// UI 的 backend 值（§10 契约不改 UI）："coreaudio"/空 → 独占（Hog+物理格式，等价 WASAPI 独占语义）；
// "coreaudio-shared" → OpenSpec.shared（等价 WASAPI 共享语义：不抢 Hog、不改物理格式）。
class CoreAudioSink : public OutSink {
public:
    bool open(const SinkOpenOpts& o, uint32_t rate, int ch, int bits) override {
        rta::platform::OpenSpec sp;
        sp.deviceId = o.device;
        sp.rate = rate;
        sp.bits = bits > 0 ? bits : 32;
        sp.channels = ch;
        sp.bufferMs = o.bufferMs > 0 ? (double)o.bufferMs : 100.0;
        sp.shared = shared_;
        // 2026-10-25（方案 C）：Hog 独占由独立开关控制，不再与 shared 绑定。
        // exclusive_ 由 make_sink 依据 PlayParams::hogExclusive 设置。
        sp.exclusive = exclusive_;
        // 1.1.2（AP-1.4）：把"本次是 DoP 承载"如实传给平台层。平台层据此在共享/网络
        // 端点上**写硬件之前**明确拒绝，并在欠载时补合法 DoP 静音帧而不是裸零。
        sp.dop = dop_;
        if (!ao_->open(sp)) {
            if (ao_->last_error_class() == rta::platform::OutputError::DeviceBusy && ao_->hog_requested()) {
                err_ = ao_->last_error();
            } else {
                err_ = std::string(rta::platform::output_error_text(ao_->last_error_class()));
                if (!ao_->last_error().empty()) err_ += "：" + ao_->last_error();
            }
            return false;
        }
        return true;
    }
    bool start() override {
        const bool ok = ao_->start();
        dlog(std::string("IO_START ok=") + (ok ? "1" : "0") +
             " shared=" + (shared_ ? "1" : "0") +
             " frames=" + std::to_string(ao_->buffer_frames()) +
             " device_running=" + (device_running() ? "1" : "0") +
             " device_shared_with_others=" + (device_shared_with_others() ? "1" : "0") +
             " phys_locked=" + (phys_locked() ? "1" : "0") +
             " client_bits=" + std::to_string(client_bits()) +
             " hog_acquired=" + (hog_acquired() ? "1" : "0"));
        return ok;
    }
    size_t buffer_frames() const override { return ao_->buffer_frames() ? ao_->buffer_frames() : 4096; }
    size_t write_one_period(const int32_t* pcm, size_t frames) override {
        const size_t w = ao_->write(pcm, frames);
        return w;
    }
    // 2026-10-25（音量修复，真 BUG）：render_loop 每 tick 调用 set_live_gain_db()
    // 但**此前没有任何 sink 覆盖它**（基类 render_loop.h:43 是空实现）
    // ⟹ 音量请求被静默丢弃，拖动音量条毫无反应。
    //
    // ⚠️ 语义关键（2026-10-25 二次修复，曾因此产生爆音）：
    //   render_loop 传进来的 db 是 **delta**（当前请求 − 起播时已应用），**不是绝对值**！
    //   源码：sink.set_live_gain_db(h.volDb->load() - h.startDb->load());
    //   所以这里必须做 base × 10^(delta/20)，其中 base = 起播时的基准增益。
    //   我第一版把 delta 直接当绝对值用（linear = 10^(delta/20)），再叠加
    //   「接管后 startDb = 硬件等效 dB」⟹ 滑块拉到 0 dB 时 delta = +16.4 dB
    //   ⟹ 3.98 倍增益 ⟹ 削波爆音。这就是"音量爆炸"的直接原因。
    //
    // 正确模型：
    //   * baseDb_ = 起播时用户请求的绝对音量（= startDb），设备层用它作为基准；
    //   * 每次收到 delta，绝对音量 = baseDb_ + delta，再换算线性增益；
    //   * 硬件音量已被接管置满（见 hw_volume_takeover），所以绝对增益完全由这里决定；
    //   * 限幅到 [-120, 0]：>0 dB 会削波，绝不允许（这是爆音的另一道闸）。
    void set_live_gain_db(double deltaDb) override {
        // 绝对音量 = 基准 + 增量（delta 语义）
        double absDb = baseDb_ + deltaDb;
        // 统一后端音量范围 [-120, +20] dB；-120 dB（<= -119.5）视为真静音
        if (absDb > 20.0) absDb = 20.0;
        if (absDb < -120.0) absDb = -120.0;
        const double linear = (absDb <= -119.5) ? 0.0 : std::pow(10.0, absDb / 20.0);
        ao_->set_gain(linear);
    }
    // 起播时调用：把"用户请求的绝对音量"设为基准（render_loop 之后只发 delta）
    void set_base_gain_db(double absDb) {
        if (absDb > 20.0) absDb = 20.0;
        if (absDb < -120.0) absDb = -120.0;
        baseDb_ = absDb;
        const double linear = (absDb <= -119.5) ? 0.0 : std::pow(10.0, absDb / 20.0);
        ao_->set_gain(linear);
    }
    void pause() override { ao_->pause(); }
    void resume() override { ao_->resume(); }
    void close() override {
        dlog(std::string("IO_CLOSE device_running=") + (device_running() ? "1" : "0") +
             " device_shared_with_others=" + (device_shared_with_others() ? "1" : "0") +
             " render_callbacks=" + std::to_string((long long)render_callbacks()) +
             " rendered=" + std::to_string(ao_->frames_rendered()));
        ao_->close();
    }
    const std::string& last_error() const override { return err_; }
    // render_loop 的节奏依赖（实测教训 2026-10-25：不实现时它零等待空转，
    // 402 次重试在 1ms 内打满 200 次超时判据 → 秒判 RENDERFAIL，设备其实正常）。
    // AUHAL 没有 WASAPI 式事件句柄：按 ≤10ms 半周期轮询。环容量 ≥4 个缓冲周期，
    // 10ms 的轮询粒度不可能追不上设备 22.7µs/帧的消费速度。
    bool wait_event(int ms) override {
        const int nap = (ms > 0 && ms < 10) ? ms : 10;
        std::this_thread::sleep_for(std::chrono::milliseconds(nap));
        return true;
    }
    long long pad_before_write() const override {
        if (auto* ca=dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->queued_frames();
        return -1;
    }
    long long last_pad() const override {
        if (auto* ca=dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->queued_frames();
        return -1;
    }
    long long device_period_frames() const override {
        if (auto* ca=dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return (long long)ca->io_period_frames();
        return -1;
    }
    long long zero_pad_full() const override {
        if (auto* ca=dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->zero_pad_full();
        return -1;
    }
    long long zero_starved() const override {
        if (auto* ca=dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->zero_starved();
        return -1;
    }
    long long zero_other() const override {
        if (auto* ca=dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->zero_other();
        return -1;
    }
    std::string zero_reason() const override {
        if (auto* ca=dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->last_zero_reason();
        return "unknown";
    }
    size_t frames_rendered() const { return ao_->frames_rendered(); }
    long long render_callbacks() const override { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? (long long)ca->render_callbacks() : -1; }
    bool restart_io() override { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->restart_io() : false; }
    uint64_t render_callbacks_raw() const { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->render_callbacks() : 0; }
    UInt32 maximum_slice_frames() const { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->maximum_slice_frames() : 0; }
    OSStatus last_render_status() const { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->last_render_status() : noErr; }
    OSStatus last_render_query() const { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->last_render_query() : noErr; }
    uint64_t io_restarts() const { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->io_restarts() : 0; }
    bool device_running() const { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->device_running() : false; }
    bool phys_locked() const { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->phys_locked() : false; }
    UInt32 client_bits() const { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->client_bits() : 0; }
    uint32_t cb_flags() const { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->last_render_flags() : 0; }
    double cb_sample_time() const { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->last_render_sample_time() : -1.0; }
    uint32_t cb_bytes() const { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->last_render_bytes() : 0; }
    uint32_t cb_frames() const { auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()); return ca ? ca->last_render_frames() : 0; }
    uint64_t underruns() const { return ao_->underruns(); }
    bool bit_perfect() const { return ao_->bit_perfect(); }
    // 2026-10-25：接管后音量条的起点 dB（原硬件音量的等效值）。
    // render_loop 的实时增益是「volDb − startDb」的**增量**，而接管已经把设备硬件音量
    // 置满并把等效增益写进设备层 ⟹ startDb 必须同步成这个等效值，否则会二次叠加：
    //   例：原硬件 0.15（−16.4 dB）→ 设备层已含 −16.4 dB，若 startDb 仍为 0，
    //   用户把音量条拉到 0 dB 时增量 = 0−0 = 0 ⟹ 实际响度还是 −16.4 dB，看起来"调不动"。
    bool hw_takeover_db(double& outDb) const {
        if (auto* p = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()))
            return p->hw_takeover_db(outDb);
        return false;
    }
    // out_peak/underruns 遥测走 OutSink 之外的直接查询（STAT 行用）
    void set_shared(bool sh) { shared_ = sh; }
    // 2026-10-25（方案 C）：严格独占开关。true = 抢 Hog（系统音量失效、其他 App 静音）；
    // false = 不抢 Hog（系统音量可用，默认）。见 OpenSpec::exclusive 的注释。
    void set_exclusive(bool ex) { exclusive_ = ex; }
    // 1.1.2：本次输出是否为 DoP 承载（决定平台层欠载补什么、能否在共享端点开流）。
    void set_dop(bool d) { dop_ = d; }
    // 1.1.2 AP-1.6：端点存活。基线里**根本没有覆盖**这个方法，于是 render_loop 的
    // 250ms 探针永远拿到基类默认的 true —— macOS 上拔掉 USB DAC / AirPlay 接收器
    // 掉网时永远不会触发 DEVICE_LOST，只能干等 201 轮超时报 RENDERFAIL。
    bool endpoint_alive() const override {
        if (auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->endpoint_alive();
        return true;
    }
    bool hog_requested() const { return ao_ ? ao_->hog_requested() : false; }
    bool hog_acquired() const { return ao_ ? ao_->hog_acquired() : false; }
    // ---- 2026-11-09：物理格式与"设备被谁用"的自证 ----
    // 这两项是「真 bit-perfect」判据的输入：物理层没锁上就一定有 HAL 转换；
    // 有别的客户端在跑就一定会被求和混音。见 src/audio/bp_verdict.h。
    bool physical_format_ok() const {
        if (auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->physical_format_ok();
        return false;
    }
    std::string physical_note() const {
        if (auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->physical_note();
        return std::string();
    }
    uint32_t physical_rate() const {
        if (auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->physical_rate();
        return 0;
    }
    int physical_bits() const {
        if (auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->physical_bits();
        return 0;
    }
    bool device_shared_with_others() const {
        if (auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->device_shared_with_others();
        return false;
    }
    // 2026-11-10：三层同率 + 整数自证（AUHAL 语义），供上层 bp_verdict 使用。
    // 每次调用重新读 nsrt/sfmt/pft，播放中被改回去能发现。
    // 一次查询拿完整结论（ok + why），避免 /api/status 为拿两个字段各做一遍
    // 3 次 AudioObjectGetPropertyData（400ms 轮询下原本是 6 次，且两次结果可能不一致）。
    rta::audio::LayerVerdict three_layer_check() const {
        if (auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) {
            auto t = ca->three_layer_state();
            t.requireVirtualInt = false;   // AUHAL 虚拟层恒 float32 是架构
            return rta::audio::three_layer_verdict(t);
        }
        rta::audio::LayerVerdict v;
        v.why = "三层格式读数未知";
        return v;
    }
    bool three_layer_ok() const { return three_layer_check().ok; }
    std::string three_layer_why() const { return three_layer_check().why; }
    bool physical_non_mixable_requested() const {
        if (auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get()))
            return ca->physical_non_mixable_requested();
        return false;
    }
    bool container_lossy() const {
        if (auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->container_lossy();
        return false;
    }
    // 后端自证的"是否经系统混音"（比 backend 字符串更可靠：AirPlay 会被后端强制成共享）
    bool shared_output_mode() const {
        if (auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->shared_mode();
        return shared_;
    }
    // 后端渲染增益（线性）。用于校验"实际写出的增益是否真的是 1.0"。
    double render_gain() const {
        if (auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) return ca->render_gain();
        return 1.0;
    }
    rta::platform::OutputError last_error_class() const { return ao_ ? ao_->last_error_class() : rta::platform::OutputError::None; }
    std::string last_error_for_lang(bool en) const {
        if (en && ao_) {
            if (auto* ca = dynamic_cast<rta::platform::CoreAudioOutput*>(ao_.get())) {
                if (!ca->last_error_en().empty()) return ca->last_error_en();
            }
        }
        return err_;
    }
    const std::string& ao_last_error() const { static const std::string s; return ao_ ? ao_->last_error() : s; }
private:
    std::unique_ptr<rta::platform::AudioOutput> ao_ = rta::platform::create_audio_output();
    bool shared_ = false;
    bool exclusive_ = false;   // 严格独占（抢 Hog）；默认 false = 系统音量可用
    bool dop_ = false;         // 1.1.2：DoP 承载（AirPlay/共享端点必须前置拒绝）
    double baseDb_ = 0.0;   // 起播时的绝对音量基准（set_live_gain_db 收到的是相对它的 delta）
    std::string err_;
};

// macOS 上不可用后端（naa）的占位：open 必然失败并把原因写进 last_error，
// 让"选到不可用后端"在界面上得到明确解释（§10：不假装出声）。
class UnavailableSink : public OutSink {
public:
    explicit UnavailableSink(std::string why) : why_(std::move(why)) {}
    bool open(const SinkOpenOpts&, uint32_t, int, int) override { return false; }
    bool start() override { return false; }
    size_t buffer_frames() const override { return 4096; }
    size_t write_one_period(const int32_t*, size_t) override { return 0; }
    const std::string& last_error() const override { return why_; }
private:
    std::string why_;
};

// Null output：完整跑 DSP，但样本直接丢掉。按实时节奏"消耗"，所以进度条与真播放一致。
// 用途：验证管线、量 CPU 占用、给频谱分析抓数据，都不必打开任何设备。
class NullSink : public OutSink {
public:
    bool open(const SinkOpenOpts& o, uint32_t rate, int ch, int bits) override {
        rate_ = rate ? rate : 44100; ch_ = ch;
        period_ = (size_t)((double)rate_ * (double)o.bufferMs / 1000.0);
        if (period_ < 256) period_ = 256;
        t0_ = now();
        return true;
    }
    bool start() override { return true; }
    size_t buffer_frames() const override { return period_; }
    size_t write_one_period(const int32_t* /*pcm*/, size_t frames) override {
        written_ += frames;
        pace(written_ / (double)rate_);
        return frames;
    }
    const std::string& last_error() const override { return err_; }
private:
    static double now() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void pace(double audioSec) const {
        for (;;) {
            const double el = now() - t0_;
            if (el >= audioSec) return;
            double ms = (audioSec - el) * 1000.0;
            if (ms > 20.0) ms = 20.0;
            std::this_thread::sleep_for(std::chrono::milliseconds((long long)(ms > 0 ? ms : 1)));
        }
    }
    uint32_t rate_ = 44100;
    int ch_ = 2;
    size_t period_ = 4410;
    size_t written_ = 0;
    double t0_ = 0.0;
    std::string err_;
};

// ---------------- 当前活跃输出端点指针与 DoP 标记（/api/volume 实时直通透传）----------------
static std::atomic<OutSink*> g_activeSink{nullptr};
// 2026-11-17（并发审计已证实）：/api/status 与 /api/volume 只拿裸指针就解引用，
// 播放线程可能同一时刻清空并析构 sink ⟹ Use-After-Free。
// 约定：**读方在锁内完成「取指针 + 调用」**；守卫析构在锁内清空指针；sink 的 unique_ptr
// 在守卫之后析构（声明顺序保证），因此清空后不可能再有读方持有它。
static std::mutex g_activeSinkMtx;
static std::atomic<bool>     g_activeDop{false};

struct ActiveSinkGuard {
    ActiveSinkGuard(OutSink* s, bool dop) {
        std::lock_guard<std::mutex> lk(g_activeSinkMtx);
        g_activeDop.store(dop);
        g_activeSink.store(s);
        if (auto* ca = dynamic_cast<CoreAudioSink*>(s)) {
            g_ps.hogRequested.store(ca->hog_requested());
            g_ps.hogAcquired.store(ca->hog_acquired());
        } else {
            g_ps.hogRequested.store(false);
            g_ps.hogAcquired.store(false);
        }
    }
    ~ActiveSinkGuard() {
        std::lock_guard<std::mutex> lk(g_activeSinkMtx);
        g_activeSink.store(nullptr);
        g_activeDop.store(false);
        g_ps.hogRequested.store(false);
        g_ps.hogAcquired.store(false);
    }
};

static std::string path_in_exe_dir(const char* name);   // 定义在后面
static void play_log(const std::string& s);              // 定义在后面
static void play_log_rotate();

// E-11: 记录上一次播放以 END pos=0 error="" 结束的状态，供下一次 START 显式归因 PLAY_ABORT
struct LastPlayEnd {
    bool isPosZeroNoErr = false;
    std::string file;
    std::chrono::steady_clock::time_point tp{};
};
static std::mutex g_lastEndMx;
static LastPlayEnd g_lastEnd;

// ---------------- 设备独占支持率探测（带重试 + 上次成功结果缓存）----------------
// 为什么需要这一层（2026-10-22 现场事故，日志 playback (4).log 第 9~23 行）：
//   第一首 44.1k FLAC 按 rate=max 探到 96000 并正常播完；紧接着播第二首，同一端点、
//   同一设置的 exclusive_rates() 却【瞬时返回空列表】（上一首独占流 sink->close() 之后
//   约 165ms，端点正在重配置/占用切换），几毫秒后同一端点又能读到 48000/96000
//   （紧接着的错误路径里 probe_formats 就证明过）。旧代码 want = rr.empty() ? 0 : rr.back()
//   把「探测为空」静默当成「跟随源率」→ 按 44100 开独占流 → 端点只支持 48k/96k 族 →
//   在写 PLAY 之前就报错退出（日志里连 PLAY 都没有）。
// 三道防线，任一条生效都不会再犯：
//   ① 探测最多 3 次、间隔 40ms，第一次非空即返回（3×40ms=120ms 的起播延迟可接受，
//      比一次误判导致整首不出声便宜得多）；
//   ② 进程内按端点键缓存【上一次成功的列表】——「上一首刚用 96k 播完整首歌」本身就是
//      设备支持 96k 的铁证，不能让一次瞬时探测为空把它抹掉（铁律 3：判据要测对东西）；
//   ③ 探测为空且无缓存时，pick_output_rate 明确标 RATEPROBE_EMPTY（decided=false），
//      绝不静默当成「探测结果是源率」。
// 缓存键含位深与声道数：16-bit 与 24-bit 的独占支持列表本来就不同，混用等于造假数据。
static std::mutex g_rateCacheMtx;
static std::map<std::string, std::vector<uint32_t>> g_rateCache;

static std::string rate_cache_key(const std::string& devId, int bits, int channels) {
    // devId 为空 = "WASAPI 默认端点"：必须解析成真实端点 id 再当键，否则用户中途换了默认设备时
    // 会把上一个设备的支持列表当成新设备的（那就是造假数据）。
    std::string id = devId;
    if (id.empty()) {
        for (const auto& d : mac_enum_devices())
            if (d.isDefault && d.hasOutput) { id = d.id; break; }
        if (id.empty()) id = "(默认端点)";
    }
    return id + "|" + std::to_string(bits) + "bit|" + std::to_string(channels) + "ch";
}
// 容量的有界性：键 = 端点 id | 位深 | 声道数，端点数最多几十个、位深 3 档、声道数也只是个位数，
// 因此总量是「端点数 × 3 × 声道数」这个量级（几十~几百条），进程生命期内无需淘汰 —— 不是内存泄漏。
//
// ⚠️ key 必须在【锁外】算好：rate_cache_key 在 devId 为空时要 enumerate()（COM + 每个端点的
//    PropertyStore，本机 39 个端点）。把 COM 枚举放进全局锁里，一旦 COM 慢/卡，会同时冻住
//    播放线程和 web 线程（这把锁被 /api/rates 用，而 webui 是单线程 accept）。
static void rate_cache_put(const std::string& devId, int bits, int channels,
                           const std::vector<uint32_t>& rates) {
    if (rates.empty()) return;                 // 空列表绝不入缓存：否则一次瞬时故障把「什么都没有」永久固化
    const std::string key = rate_cache_key(devId, bits, channels);   // 锁外（可能 enumerate）
    std::lock_guard<std::mutex> lk(g_rateCacheMtx);
    g_rateCache[key] = rates;
}
static std::vector<uint32_t> rate_cache_get(const std::string& devId, int bits, int channels) {
    const std::string key = rate_cache_key(devId, bits, channels);   // 锁外（可能 enumerate）
    std::lock_guard<std::mutex> lk(g_rateCacheMtx);
    const auto it = g_rateCache.find(key);
    return it == g_rateCache.end() ? std::vector<uint32_t>() : it->second;
}

// 独占支持率探测：最多 tries 次、每次间隔 40ms，第一次非空即返回并刷新缓存。
// 不修改 wasapi_out.h 的行为 —— 重试策略只属于「调用方知不知道自己被瞬时态坑过」这一层。
static std::mutex g_presetProbeHookMtx;
struct CoreAudioProbeMockEntry {
    bool valid = false;
    std::string name;
    std::vector<uint32_t> rates;
    bool airplay = false;
    bool sharedOnly = false;
};
struct PresetCoreAudioProbeHook {
    bool active = false;
    std::map<std::string, CoreAudioProbeMockEntry> byDevId;
};
static PresetCoreAudioProbeHook g_presetCoreAudioHook;

static bool lookup_coreaudio_mock_entry(const std::string& devId, CoreAudioProbeMockEntry& out) {
    std::lock_guard<std::mutex> lk(g_presetProbeHookMtx);
    if (!g_presetCoreAudioHook.active) return false;
    auto it = g_presetCoreAudioHook.byDevId.find(devId);
    if (it == g_presetCoreAudioHook.byDevId.end() && !devId.empty()) {
        it = g_presetCoreAudioHook.byDevId.find("");
    }
    if (it == g_presetCoreAudioHook.byDevId.end() || !it->second.valid) return false;
    out = it->second;
    return true;
}

static std::vector<uint32_t> probe_exclusive_rates(const std::string& deviceId, int bits,
                                                   int channels, int tries = 3) {
    CoreAudioProbeMockEntry mock;
    if (lookup_coreaudio_mock_entry(deviceId, mock)) {
        return mock.rates;
    }
    std::vector<uint32_t> rr;
    for (int i = 0; i < tries; ++i) {
        if (i > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(40));   // 等端点从「刚关闭独占流」的重配置里恢复
        // macOS：CoreAudio caps() 是对设备的真实查询（AudioObjectGetPropertyData），语义等价
        auto out = rta::platform::create_audio_output();
        if (out) {
            const auto c = out->caps(deviceId);
            rr = c.rates;
        }
        if (!rr.empty()) { rate_cache_put(deviceId, bits, channels, rr); return rr; }
    }
    return rr;                     // 全空：调用方按「探测为空」处理（不是结论）
}

// 探测 + 缓存兜底：探测为空时退回该端点/位深/声道上一次成功的列表，并记一行 RATEPROBE_STALE。
// 为什么能力检查也要走这一层：rate=max 那一步即使靠缓存拿到了 96000，如果紧接着的能力检查
// 又探测为空，位深循环会认为「该位深什么都不支持」→ 仍旧硬失败 —— 缓存只救第一步等于没救。
// ⚠️ 如实说明：重试与缓存这两层依赖真实设备的瞬时态，没有自动化测试覆盖（离线造不出
//    端点重配置窗口），只有代码审查 + 逻辑推演 + 现场日志形态推演。
static std::vector<uint32_t> probe_rates_cached(const std::string& deviceId, int bits, int channels,
                                                const char* why, int tries = 3,
                                                bool allowStale = true) {
    std::vector<uint32_t> rr = probe_exclusive_rates(deviceId, bits, channels, tries);
    if (!rr.empty()) return rr;
    if (!allowStale) return rr;      // refresh=1：强制探测，绝不拿旧缓存冒充新结果
    rr = rate_cache_get(deviceId, bits, channels);
    if (!rr.empty()) {
        play_log(std::string("RATEPROBE_STALE ") + why + " 探测为空，沿用上次结果（最高 " +
                 std::to_string(rr.back()) + " Hz） bits=" + std::to_string(bits) +
                 " device=" + (deviceId.empty() ? std::string("默认端点") : deviceId));
    }
    return rr;
}
static void meta_on_play(const std::string& file);       // 定义在后面:播放触发的元数据补全(后台线程)

// F1：非法 UTF-8 的 file/dir 参数统一在此挡下 —— 记一行 play_log WARN（原始字节
// 十六进制前 64 字节，不含解释），返回统一错误 JSON。绝不把非法字节交给 fs::u8path。
static std::string utf8_path_reject(const std::string& path) {
    std::string hex;
    char b[4];
    const size_t nb = path.size() < 64 ? path.size() : 64;
    for (size_t i = 0; i < nb; ++i) { std::snprintf(b, sizeof(b), "%02X", (unsigned char)path[i]); hex += b; }
    play_log("WARN 拒绝非UTF-8路径 原始字节[" + std::to_string(path.size()) + "B]=" + hex);
    return "{\"ok\":false,\"error\":\"路径编码非 UTF-8(请用浏览器或 UTF-8 客户端)\"}";
}

// F2：enriched 语义 —— 「真的被在线补过」：任一字段 source ∈ 在线源集合，或缓存过封面。
// 只有本地 tag/user 写入的基本标签（如 studio 曲目自带 title/album）不再误显示「已补全」。
static bool meta_enriched(const rta::meta::TrackMeta& tm) {
    if (!tm.coverRelPath.empty()) return true;
    for (const auto& kv : tm.fields) {
        const std::string& s = kv.second.source;
        if (s == "qq" || s == "netease" || s == "itunes" || s == "lrclib" ||
            s == "musicbrainz" || s == "wiki" || s == "llm") return true;
    }
    return false;
}

// F1 兜底：播放线程里 recent_add 要的文件名主干。队列项理论上都来自已校验端点，
// 但 rlplayer-queue.txt 可被旧版本/手工编辑写坏 —— 非法字节绝不能进 fs::u8path
//（播放线程里抛异常 = 整进程终止），此时直接用原串当标题兜底。
static std::string stem_or_self(const std::string& file) {
    if (!valid_utf8(file)) return file;
    return pathToUtf8(fs::u8path(file).stem());
}

// 后端标识的**历史别名** → 现名（2026-11-09 改名）。
//
// 为什么要这一层、而不是把字面量全局替换干净就算完：
//   老用户的 rlplayer-settings.conf 里存着 backend=wasapi / wasapi-shared。
//   字面量一改，这些配置会解析成"未知后端"——在 make_sink 里那等于落回 CoreAudio 独占，
//   看着能用，但**共享模式的用户会被静默升格成独占**（抢 Hog、屏蔽其它 App）。
//   macOS 上从来没有过 WASAPI，这两个字符串只是当年"不改 UI 契约"留下的内部值；
//   名字该改，老配置该继续认。
static std::string normalize_backend_id(const std::string& v) {
    if (v == "wasapi-shared") return "coreaudio-shared";
    if (v == "wasapi")        return "coreaudio";
    return v;
}

// 输出通道模式（F-5 的 outMode 取值）—— **mac 口径**，不是上游的 pcm|dop|native。
//   上游 outMode 表达的是"1-bit 通路怎么走"；mac 没有 ASIO 原生 DSD 通道，
//   Native DSD 在 /api/play 就被明确拒绝（见那里的 dsdnative 门），
//   所以这里表达的是**输出通道的独占/共享语义**，DSD 与否由 dsd/dsdRate 单独表达。
//   ★ 绝不允许出现 "coreaudio" / "asio" / "native"：那是 Windows 的虚构通路（A-5 事故教训）。
static std::string out_mode_of_backend(const std::string& backend) {
    if (backend == "coreaudio-shared") return "shared";   // CoreAudio 共享（系统混音）
    if (backend == "null")          return "null";     // 只跑 DSP 不出声
    if (backend == "upnp")          return "upnp";     // 投放：格式由远端渲染器决定
    // 空 / "coreaudio" / 未知历史值（含老 conf 的 "asio"）一律落到 CoreAudio 独占 ——
    // 与 make_sink 的第二道闸完全同一口径（那边也是 else → CoreAudioSink 独占）。
    return "coreaudio";
}

static std::unique_ptr<OutSink> make_sink(const PlayParams& p) {
    // 守门（261024-01 #9）：backend=upnp 由 /api/play 直接转交投放会话，本地播放线程根本不该启动。
    // 万一将来有别的路径漏过来，也绝不能落到默认的本地独占后端 —— 那会真的接管本机声卡。
    if (p.backend == "upnp")           return std::make_unique<NullSink>();
    if (p.backend == "null")           return std::make_unique<NullSink>();
    // macOS（§10 契约不改 UI）：UI 的 backend 值映射到 CoreAudio 的两种模式。
    // "coreaudio"/空 → 独占（Hog+物理格式，等价 WASAPI 独占语义）；
    // "coreaudio-shared" → shared（OpenSpec.shared 按 WASAPI 共享语义设计）。
    // naa 在 macOS 无驱动体系：造一个必然 open 失败的 sink，把"不支持"如实报到界面。
    if (p.backend == "naa")
        return std::make_unique<UnavailableSink>("macOS 版暂不支持 NAA / RTANet 推流（Windows 专属后端）");
    // 2026-10-25（task-12）：ASIO 分支已删除。未知/历史 backend 值（含老 conf 里的 "asio"）
    // 一律落到 CoreAudio 独占 —— 前端 migrateRemovedBackend() 会先把它降级成 wasapi 并提示，
    // 这里是第二道闸：即便绕过 UI 直接调 /api/play，也不会落到一个空指针或假装成功。
    auto s = std::make_unique<CoreAudioSink>();
    s->set_shared(p.backend == "coreaudio-shared");
    // 1.1.2：DSD 档位 >= 64 即 DoP 承载（DirectSDM 也走 DoP 装箱）。
    s->set_dop(p.dsd >= 64);
    // 2026-10-25（方案 C）：Hog 独占开关。共享模式本来就不该抢 Hog。
    s->set_exclusive(p.hogExclusive && p.backend != "coreaudio-shared");
    return s;
}

// ---------------- UPnP / DLNA 输出后端（261024-01 #9）----------------
// 用户原话：「输出，后端没有 UPNP 选项，那你是怎么测试连接我的数播的？漏了就给我加上」。
//
// 设计：不另起一套控制。后端下拉选中 upnp 后，播放启动路径（/api/play、/api/skip）
// 把曲目交给现有的 CastManager（cast_service.h：本地 HTTP 供源 + AVTransport），
// 底栏的暂停 / 跳转 / 停止也映射到同一条投放会话 —— 一条会话、一个状态源。
//
// 已知限制（写进 docs/WIP-t24-out.md）：投放按「源文件原采样率」供源，
// 不经过播放器的升频 / 滤波器 / EQ / 音量 / DSP 链（cast_service 只做解码 → WAV/DoP）。
// 要"把 DSP 处理后的流实时推给渲染器"需要另外的牵引式流式供源，本轮不做。
static std::atomic<bool> g_upnpPlayer{false};   // true = 当前"播放器"由投放会话承担
static std::atomic<bool> g_upnpQueueActive{false}; // true = upnp_queue_thread 正在托管队列推进与切歌过渡

static std::mutex g_activeCastMtx;
static std::string g_activeCastDev;
static std::map<std::string, rta::net::UpnpDevice> g_cachedUpnpByKey;
static std::map<std::string, std::string> g_cachedApNameByLoc;

static void set_active_cast_dev(const std::string& dev) {
    std::lock_guard<std::mutex> lk(g_activeCastMtx);
    g_activeCastDev = dev;
}
static std::string get_active_cast_dev() {
    std::lock_guard<std::mutex> lk(g_activeCastMtx);
    return g_activeCastDev;
}
static void cache_discovered_cast_devices(const std::vector<rta::net::UpnpDevice>& devs,
                                          const std::vector<rta::net::AirPlayDevice>& apDevs) {
    std::lock_guard<std::mutex> lk(g_activeCastMtx);
    for (const auto& d : devs) {
        if (!d.location.empty()) g_cachedUpnpByKey[d.location] = d;
        if (!d.name.empty()) g_cachedUpnpByKey[d.name] = d;
        if (!d.udn.empty()) g_cachedUpnpByKey[d.udn] = d;
        if (!d.host.empty()) g_cachedUpnpByKey[d.host] = d;
    }
    for (const auto& a : apDevs) {
        const std::string endpointHost = a.host.find(':') == std::string::npos ? a.host : "[" + a.host + "]";
        const std::string loc = "airplay://" + endpointHost + ":" + std::to_string(a.port);
        if (!a.name.empty()) g_cachedApNameByLoc[loc] = a.name;
    }
}

// DSD 源（.dsf/.dff）必须走 DoP 打包：cast_service 对未开 DoP 的 DSD 会明确拒绝，
// 而不是悄悄转码成 PCM 降质输出（铁律 3）。
static bool upnp_is_dsd_file(const std::string& file) {
    const std::string ext = rta::audio::lowerExt(file);
    return ext == ".dsf" || ext == ".dff";
}

static std::string conf_get(const std::string& key, const std::string& def = std::string());

static bool is_src_or_follow_rate(const std::string& rate) {
    return rate.empty() || rate == "src" || rate == "follow";
}

struct CastPlaybackUpsampleDecision {
    bool applyUpsample = false;
    std::string requestedRate;
    std::string filterName;
    std::string filterNx;
    std::string policyName = "compatible";   // rateFamilyPolicy（投放升频跟随该策略）
};

// 投放实际升频统一跟随全局「播放方式 / 升频开关」，独立 cast_upsample 不再能反向覆盖：
//   1. directsdm == 1（含 DSD 源原音直通）→ 不升频；
//   2. dsd >= 64（DSD 升频）→ 升频（rate 为 src/follow/空 时对 PCM 源按 max 升频；DSD 源仍 DoP 直通）；
//   3. rate 非 src/follow/空（PCM 升频，且 directsdm != 1）→ 升频；
//   4. rate=src/follow/空 且 dsd < 64（含仅设 filter 的 custom）→ 按直通处理，不升频。
static CastPlaybackUpsampleDecision resolve_cast_upsample_from_playback(
    const std::string& rate,
    int dsdLevel,
    bool directSdm,
    const std::string& filter,
    bool castUpsampleOptIn = false,
    const std::string& filterNx = "")
{
    CastPlaybackUpsampleDecision d;
    d.filterName = filter;
    d.filterNx = filterNx;

    // ⓪ 用户在「投放」里显式勾选「投放升频」（cast_upsample=1）→ 优先按投放自身意图。
    //
    // 2026-11-21（用户实测：「设备声明了 192 但一直不升频」）：
    //   旧实现里投放升频**完全从属于**全局播放方式：只有全局 rate 不是 src/follow/空、
    //   或 dsd>=64、或非 directsdm 时才升频。而全局输出采样率默认是「跟随系统」，
    //   于是 applyUpsample 恒为 false，用户在投放区选的 cast_upsample_ceiling=192000
    //   根本没有机会参与判断（cast_upsample_plan.h 第一句就是 if(!applyUpsample) → "off"）。
    //   用户看到的「声明了 192 却不升频」就是这么来的：那个 192 是**上限**，不是开关。
    //
    // 现在：投放可以独立选择升频；显式勾选时目标取 max（= min(上限, 渲染器声明最高率)），
    // 由 cast_upsample_plan 的 max 分支按 ceiling 与渲染器能力收口。
    // 未勾选时行为与以前**完全一致**（仍跟随全局播放方式），所以这是纯增量。
    // ⚠️ 原音直通必须**跟随源**（用户 2026-11-21 明确要求），勾了投放升频也不许改。
    // 原音直通在预设里的特征：rate=src（跟随源）+ dsd=0 + 无 filter + 非 directsdm。
    // 只在 directsdm 上设防是不够的 —— bitperfect 档写的是 rate=src，directsdm=0，
    // 光看 directsdm 会漏掉它，于是"直通"被静默重采样，正是要避免的事。
    const bool bitPerfectIntent = (rate == "src") && dsdLevel == 0 && filter.empty();
    if (castUpsampleOptIn && !directSdm && !bitPerfectIntent) {
        d.applyUpsample = true;
        d.requestedRate = is_src_or_follow_rate(rate) ? std::string("max") : rate;
        return d;
    }

    if (directSdm) {
        d.applyUpsample = false;
        d.requestedRate = rate;
        return d;
    }
    if (dsdLevel >= 64) {
        d.applyUpsample = true;
        d.requestedRate = is_src_or_follow_rate(rate) ? std::string("max") : rate;
        return d;
    }
    if (!is_src_or_follow_rate(rate)) {
        d.applyUpsample = true;
        d.requestedRate = rate;
        return d;
    }
    d.applyUpsample = false;
    d.requestedRate = rate;
    return d;
}

static CastPlaybackUpsampleDecision current_cast_upsample_from_conf() {
    const std::string rate = conf_get("rate", "");
    const auto dsd = parse_dsd_setting(conf_get("dsd", "0"));
    const std::string dir = conf_get("directsdm", "0");
    const bool directSdm = (dir == "1" || dir == "true");
    const std::string filter = conf_get("filter", "");
    const std::string filterNx = conf_get("filterNx", "");
    // cast_upsample=1 表示用户在投放区显式要求升频（独立于全局播放方式）。
    const std::string castUp = conf_get("cast_upsample", "0");
    const bool castOptIn = (castUp == "1" || castUp == "true");
    auto d = resolve_cast_upsample_from_playback(rate, dsd.level, directSdm, filter, castOptIn, filterNx);
    const std::string pol = conf_get("rateFamilyPolicy", "compatible");
    d.policyName = rta::audio::valid_rate_family_policy(pol) ? pol : std::string("prefer");
    return d;
}

/// 投放升频上限（用户设置的「本机天花板」）。
///
/// 2026-11-21（用户实测）：这个值原本是一个**与设备无关的固定数**。
/// 用户设备声明 192k、源 48k，但上限停在 96000，于是 cap=min(96000,192000)=96000、
/// 设备声明的 192k 被 `r <= cap` 过滤掉 ⟹ 明明能升频却一直按源直供。
/// 用户的原话是「那个数值不应该根据 UPnP 的源自动变动吗」—— 对，设备声明本来就该是
/// 能力上限的第一来源，不该让一个手填的固定数把它压住。
///
/// 现在新增 `auto`（默认值）：表示「不设额外天花板，按渲染器声明与本机策略取」。
/// 返回 0 就是 auto 的哨兵值 —— cast_upsample_plan 里 `min_non_zero` 把 0 当作
/// 「该侧没有约束」，于是 cap 直接等于渲染器声明最高率，正是想要的行为。
/// 显式选了具体档位（96k/192k/384k/768k）仍按用户意愿当硬天花板，行为不变。
static uint32_t parse_cast_upsample_ceiling_str(const std::string& c) {
    if (c == "auto" || c.empty()) return 0;      // 0 = 跟随设备声明，不额外设限
    if (c == "96000") return 96000;
    if (c == "192000") return 192000;
    if (c == "384000") return 384000;
    if (c == "768000") return 768000;
    return 0;                                    // 无法识别的历史值 → 回到跟随设备，不猜
}

static uint32_t get_cast_upsample_ceiling() {
    return parse_cast_upsample_ceiling_str(conf_get("cast_upsample_ceiling", "auto"));
}

// 把一条曲目交给投放会话。切歌 / 重播都走这里：先停旧会话再起新会话
//（CastManager 同一时刻只允许一条会话）。失败原因原样返回，界面直接显示，不假装成功。
static bool upnp_start_track(const PlayParams& p, const std::string& file, std::string& err) {
    if (p.upnpDev.empty()) {
        err = "未选择 UPnP / DLNA 渲染器：设置 → 输出 → 目标渲染器（点「重新发现」刷新列表）";
        return false;
    }
    if (file.empty()) { err = "未指定曲目"; return false; }
    rta::net::CastStartParams cp;
    cp.dev  = p.upnpDev;
    cp.file = file;
    cp.port = 8912;
    cp.rate = 0;              // 0 = 按源文件原采样率供源
    // bits 必须留 0：cast_service 只在 rate==0 && bits==0 时走「源 WAV 原文件直供」的
    // 逐位直通分支；传了非 0 位深会落进重采样/位深转换分支，等于悄悄降质。
    cp.bits = 0;
    cp.seconds = 0.0;
    // DSD 源必须 DoP 打包（cast_service 对未开 DoP 的 DSD 会明确拒绝 —— 铁律 3：不悄悄转码降质）
    cp.dop = !rta::net::CastManager::is_airplay_dev(p.upnpDev) &&
             (upnp_is_dsd_file(file) || p.dsd >= 64);
    cp.initialVolumeDb = std::isfinite(p.volume) ? std::clamp(p.volume, -120.0, 20.0) : -20.0;
    const auto castDec = current_cast_upsample_from_conf();
    cp.applyUpsample = castDec.applyUpsample;
    // 强制目标率与上限仅在全局升频开启时生效。
    cp.forceUpsampleRate = castDec.applyUpsample && (conf_get("cast_upsample_force", "0") == "1");
    cp.ceilingRate = get_cast_upsample_ceiling();
    cp.filterName = castDec.filterName;
    cp.filterNx = castDec.filterNx;
    cp.requestedRate = castDec.requestedRate;
    cp.rateFamilyPolicy = castDec.policyName;
    {
        std::string gv = p.gpuVendor.empty() ? conf_get("gpuvendor", "auto") : p.gpuVendor;
        gv = rta::dsp::normalize_gpu_vendor(gv);
        cp.gpuVendor = gv;
        rta::dsp::set_gpu_vendor(gv);
        rta::dsp::GpuBridge::instance().reload();
    }
    rta::net::CastManager::instance().stop();
    const auto r = rta::net::CastManager::instance().start(cp);
    if (!r.ok) {
        set_active_cast_dev("");
        const bool isAp = rta::net::CastManager::is_airplay_dev(p.upnpDev);
        err = (isAp ? "AirPlay 投放启动失败：" : "UPnP 投放启动失败：") + r.error;
        return false;
    }
    set_active_cast_dev(p.upnpDev);
    return true;
}

// 投放模式下写播放器状态：底栏从 /api/status 读这些字段，必须与投放会话口径一致。
static void upnp_mark_player_state(const std::string& file, bool ok, const std::string& err, const std::string& dev = "") {
    auto& ps = g_ps;
    std::lock_guard<std::mutex> lk(ps.mtx);
    std::string targetDev = dev;
    if (targetDev.empty()) {
        targetDev = rta::net::CastManager::instance().get_state().device;
        if (targetDev.empty()) targetDev = conf_get("upnpdev", "");
    }
    const bool isAp = rta::net::CastManager::is_airplay_dev(targetDev);
    if (ok) {
        ps.current = file;
        ps.error.clear();
        ps.bpState = "no";
        ps.bpWhy = isAp ? "AirPlay 投放：44100 Hz / 16 bit ALAC，端到端逐位未获验证"
                        : "UPnP 投放：源文件按原采样率供源，本机不做升频；接收端是否重采样由对方决定（本机 DSP 未介入）";
        ps.rgMode = "bypassed";
        ps.rgAppliedDb = 0.0;
        ps.rgClipLimited = false;
        ps.rgSource = isAp ? "airplay:bypassed" : "upnp:bypassed";
        ps.rgNote = isAp ? "AirPlay 投放：源文件经 ALAC 编码推流，本机 ReplayGain 旁路"
                         : "UPnP 投放：源文件直供，本机 ReplayGain 旁路";
        // F-5：投放模式下区分 AirPlay 与 UPnP，不谎报 bit-perfect
        ps.outMode        = isAp ? "airplay" : "upnp";
        ps.outTransport   = isAp ? "airplay" : "upnp";
        ps.outDsdLevel    = 0;
        ps.outDsdRate     = 0;
        ps.outCarrierRate = 0;
        ps.outModFamily.clear();
        ps.outModOrder    = 0;
        ps.outFallbackWhy = isAp ? "AirPlay 投放：44100 Hz / 16 bit ALAC 网络推流（非 bit-perfect）"
                                 : "UPnP 投放：输出格式与采样率由远端渲染器决定（本机 DSP 未介入，无法自证）";
    } else {
        ps.error = err;
        ps.bpState = "no";
        ps.bpWhy = err;
    }
}

// 投放起播的统一收尾：先把播放器状态归位，再触发与本地播放**同一套**的元数据补全。
// 2026-10-30 用户实测（投放不放歌时歌词不补、取消投放立刻补）：投放的 5 个起播点
// （/api/lib/play、/api/play、/api/skip、/api/cast/start、自动下一曲）此前只调
// upnp_mark_player_state、从不调 meta_on_play ⟹ 投放期间 metabase 永远没有新记录，
// /api/lyrics 三路（sidecar / 内嵌 / metabase）全空，界面停在「没有歌词」。
// 两件事绑在一个入口，将来再加投放起点也不会只接一半。
static void upnp_note_started(const std::string& file, const std::string& dev = "") {
    upnp_mark_player_state(file, true, "", dev);
    meta_on_play(file);
    auto& ps = g_ps;
    std::string targetDev = dev;
    if (targetDev.empty()) {
        targetDev = rta::net::CastManager::instance().get_state().device;
        if (targetDev.empty()) targetDev = conf_get("upnpdev", "");
    }
    const bool isAp = rta::net::CastManager::is_airplay_dev(targetDev);
    // The asynchronous worker has not decoded/opened anything yet. Unknown input
    // metadata remains unknown; /api/signal reads the live CastState once ready.
    std::ostringstream sig;
    sig << "{\"src\":\"" << jesc(file) << "\""
        << ",\"device\":\"" << jesc(targetDev) << "\""
        << ",\"transport\":\"" << (isAp ? "airplay" : "upnp") << "\""
        << ",\"inRate\":0,\"inBits\":0,\"inCh\":0"
        << ",\"outRate\":0,\"outBits\":0,\"outCh\":0"
        << ",\"latencyKnown\":false,\"latencyMs\":0,\"latencySource\":\"\""
        << ",\"bitPerfect\":\"no\",\"bitPerfectWhy\":\"Remote output has not been verified bit-for-bit\"}";

    std::lock_guard<std::mutex> lk(ps.mtx);
    ps.signal = sig.str();
}

// ---------------- NAA 端点自动发现（261024-01 #11）----------------
// 用户原话：「NAA 端点（host:port）这个选项不应该出现啊，应该是自动获取的啊」。
// 探测本体在 tools/naa_discover.h（与 CLI naa_scan 共用）。这里做异步任务：
// Web UI 是单线程 accept，同步扫 254 个主机（每个最长 300ms）会把 /api/status 全部堵住，
// 所以扫描放后台线程，前端轮询同一端点直到 scanning=false。
static std::string naa_discover_json(bool) {
    return "{\"ok\":false,\"error\":\"macOS 版暂不支持 NAA 端点发现（Windows 专属）\"}";
}

// ---------------- Native DSD 采样率判定（上游 6bd21a6）----------------
// Native DSD 按源位率直通，不做升频。
// ⚠️ 2026-10-25 修：这里原来只认 "" 和 "src"，而**设置页/conf 里「跟随源」写的是 "follow"**
//（ui_script.h 的 sRate 第一项、rtaweb.cpp 的 rateAuto 也都把 follow 当跟随源）。
// 后果是 GUI 用户明明选的就是「跟随源」，却被告知「请改成跟随源」——永远用不了原生 DSD。
// 现在三种等价写法都接受；"max"（要升频）和具体数字（要换率）仍然明确拒绝。
// ---------------- DirectSDM：源 DSD 与目标 DSD 同速率时的逐位直通 ----------------
// 判定必须在解码之前：DSD256 整曲解成 PCM 要几百 MB，先判再决定路径。
static bool direct_sdm_eligible(const PlayParams& p, const DsdInfo& info, std::string& why) {
    if (p.dsdNative) { why = "DSD Native 还没实现（它走 Native DSD 驱动通道，不是 DoP）"; return false; }
    if (p.dsd < 64) { why = "输出不是 DSD：把 SDM 页的比特率选成 DSD64/128/256（DoP）"; return false; }
    bool anyProc = !p.eqFile.empty() || !p.convIr.empty() || p.loudness;
    if (g_peq && g_peq->has_effect()) anyProc = true;
    rta::dsp::replaygain::Mode rgm = rta::dsp::replaygain::Mode::Off;
    if (rta::dsp::replaygain::parse_mode(p.rgMode, &rgm) && rgm != rta::dsp::replaygain::Mode::Off) anyProc = true;
    for (int i = 0; i < 8; ++i) if (p.trim[i] != 0.0) anyProc = true;
    if (p.outChannels > 0 && p.outChannels != info.channels) anyProc = true;   // 声道数变化也是处理

    const auto elig = rta::audio::evaluate_direct_dsd(info.rate, info.channels, p.dsd, p.dsdNative, anyProc, p.volume != 0.0);
    why = elig.why;
    return elig.eligible;
}

// 直接播放 DSD 源：1-bit 流按 16 位整数倍切片 → DoP 24-bit 载波 → 输出后端。
// 不经过 PCM、不调制、不做音量/抖动 —— 这正是"逐位一致"的前提。
static bool play_one_direct(const std::string& file, const PlayParams& p) {
    auto& ps = g_ps;
    play_log_rotate();
    g_dbgPeak.store(0.0);
    g_dbgClip.store(0);
    RtTune rt = rta::audio::apply_playback_tuning();
    struct RtGuard { RtTune* t; ~RtGuard() { rta::audio::release_playback_tuning(*t); } } rtg{ &rt };
    try {
        ps.decodeMs.store(0);
        ps.ffmpegMs.store(0);
        ps.wavReadMs.store(0);
        ps.dspChunkUs.store(0);
        ps.dspTotalUs.store(0);
        ps.dspChunks.store(0);
        {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.error.clear();
        }
        const auto t_dsd_0 = std::chrono::steady_clock::now();
        DsdStream src = read_dsd(file);
        const auto t_dsd_1 = std::chrono::steady_clock::now();
        const double dsdMs = std::chrono::duration<double, std::milli>(t_dsd_1 - t_dsd_0).count();
        ps.decodeMs.store((long long)(dsdMs + 0.5));
        if (src.rate == 0 || src.bits == 0) {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.error = "DSD 解码结果为空：" + file;
            return false;
        }
        // 共享模式不支持 DoP/DSD：共享会经系统混音引擎重采样，DoP 载波（0x05/0xFA 标记）
        // 一旦被重采样就不再是合法 DoP，接收端判非法并静音 —— 必须明确报错而不是降质播放。
        if (p.backend == "coreaudio-shared") {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.error = "共享模式不支持 DoP/DSD（共享会重采样破坏 DoP 载波），请切换到独占模式。";
            return false;
        }
        const uint32_t srcRateOrig = src.rate;
        // ---- F-3：DSD→DSD 速率转换（同族整数倍）----
        // 只在"目标档位与源不同"时做；同速率完全不进这里（保持逐位直通）。
        // 失败必须明确报错并回退普通路径，绝不静默按源速率播（那会让用户以为升频生效了）。
        // 注意：必须在速率转换后，基于实际有效流计算 carrier / totalFrames / CUE frameEnd / 信号链！
        bool isConvertedRate = false;
        int dsdEffOrder = 0;
        if (p.dsd >= 64) {
            const uint32_t base = (src.rate % 48000u == 0) ? 48000u : 44100u;
            const uint32_t targetRate = rta::dsp::dsd_rate(p.dsd, base);
            if (targetRate != src.rate) {
                const auto plan = rta::dsp::plan_dsd_rate(src.rate, targetRate);
                if (plan.ok()) {
                    // ★ 1.1.2 真机实测（2026-11-03）：**先问设备能不能收，再做转换**。
                    //   旧顺序是先整轨转换、再检查载波 —— 实测 227 秒 DSD64→DSD128 转换花了
                    //   41.6 秒（DSD_RATE rt=5.78、ms=41628），然后才报"设备不支持 352800 Hz"。
                    //   结果：用户看到"正在播放 0:00"的假象近一分钟，白算一遍、白占一份内存。
                    //   探测是只读的、毫秒级，必须在贵的操作之前完成。
                    if (p.backend.empty() || p.backend == "coreaudio") {
                        const uint32_t wantCarrier = targetRate / 16u;
                        const std::vector<uint32_t> pre = probe_exclusive_rates(p.device, 24, src.channels);
                        bool okPre = false;
                        for (auto r : pre) if (r == wantCarrier) okPre = true;
                        if (!okPre) {
                            std::string list;
                            for (size_t i = 0; i < pre.size(); ++i) { if (i) list += " / "; list += std::to_string(pre[i]); }
                            play_log("DSD_RATE_SKIP device_carrier_unsupported want=" + std::to_string(wantCarrier) +
                                     " device=" + p.device);
                            std::lock_guard<std::mutex> lk(ps.mtx);
                            ps.error = pre.empty()
                                ? ("设备独占支持列表为空（端点不可用或 24-bit 容器不被接受），无法确认 DirectSDM 所需的 DoP 载波 " +
                                   std::to_string(wantCarrier) + " Hz。")
                                : ("设备不支持 DirectSDM 所需的 DoP 载波 " + std::to_string(wantCarrier) +
                                   " Hz。设备支持：" + list);
                            return false;
                        }
                    }
                    try {
                        rta::audio::DsdStream converted;
                        const auto cr = rta::dsp::convert_dsd_stream(src, targetRate,
                                                                     rta::dsp::DsdRateConvertConfig{}, converted);
                        dsdEffOrder = cr.effectiveOrder;
                        play_log("DSD_RATE src=" + std::to_string(src.rate) + " dst=" +
                                 std::to_string(targetRate) + " rt=" + std::to_string(cr.realtimeFactor) +
                                 " headroomDb=" + std::to_string(cr.headroomDb) +
                                 " ms=" + std::to_string(cr.totalMs) +
                                 (cr.steppedDown ? (" stepdown=" + cr.stepDownReason) : std::string()));
                        src = std::move(converted);
                        isConvertedRate = true;
                    } catch (const std::exception& e) {
                        std::lock_guard<std::mutex> lk(ps.mtx);
                        ps.error = std::string("DSD 速率转换失败（不按源速率静默播放）：") + e.what();
                        return false;
                    }
                } else {
                    std::lock_guard<std::mutex> lk(ps.mtx);
                    ps.error = "DSD 速率转换不可行：" + plan.note;
                    return false;
                }
            }
        }

        const uint32_t actualRate = src.rate;
        const uint32_t carrier = actualRate / 16u;
        const int      ch = src.channels;
        const size_t   totalFrames = (size_t)(src.bits / 16ull);   // 转换后实际 DoP 帧数（每声道）
        if (totalFrames == 0) {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.error = "DSD 数据不足一个 DoP 帧（16 位）";
            return false;
        }

        // ---- CUE 分轨（基于转换后实际有效速率与 DoP 帧数计算切片范围）----
        size_t frameBase = 0, frameCount = totalFrames;
        if (p.cueStart >= 0.0) {
            const auto sp = rta::audio::plan_direct_dsd_slice(actualRate, src.bits, p.cueStart, p.cueEnd);
            if (!sp.cueValid) {
                play_log("CUE_REJECT " + sp.cueError + " cue=" + cue_range_text(p.cueStart, p.cueEnd) +
                         " file=" + file);
                std::lock_guard<std::mutex> lk(ps.mtx);
                ps.error = sp.cueError;
                return false;
            }
            frameBase = sp.frameBase;
            frameCount = sp.frameCount;
            const double fileSec = (double)totalFrames / (double)carrier;
            play_log("CUE_RANGE cue=" + cue_range_text(p.cueStart, p.cueEnd) +
                     " base=" + std::to_string(frameBase) + " frames=" + std::to_string(frameCount) +
                     " carrier=" + std::to_string(carrier) + " fileSec=" + std::to_string(fileSec) +
                     " path=direct-sdm file=" + file);
        }
        const size_t frameEnd = frameBase + frameCount;
        rta::audio::DirectDsdSlicePlan spanPlan;
        spanPlan.effectiveRate = actualRate;
        spanPlan.carrierRate = carrier;
        spanPlan.totalBits = src.bits;
        spanPlan.totalDoPFrames = totalFrames;
        spanPlan.frameBase = frameBase;
        spanPlan.frameCount = frameCount;
        spanPlan.frameEnd = frameEnd;
        const auto span = rta::audio::validate_direct_dsd_span(spanPlan, (size_t)ch,
            [&](size_t c) { return c < src.data.size() ? src.data[c].size() : size_t{0}; });
        if (!span.ok) {
            play_log("DSD_SPAN_REJECT " + span.why);
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.error = "DSD 数据与声明不一致：" + span.why;
            return false;
        }

        // 设备能力：DoP 载波率是源 DSD/16，本机 DAC 不一定支持（DSD256 要 705.6 kHz）。
        // HF-01 接线（2026-10-22）：空支持列表一律当「不支持/端点异常」，绝不静默放行（交接单 §6）。
        // DoP 固定 24-bit 容器，不参与位深回退（维持现状）。
        if (p.backend.empty() || p.backend == "coreaudio") {
            const std::vector<uint32_t> rates = probe_exclusive_rates(p.device, 24, ch);
            bool ok = false;
            for (auto r : rates) if (r == carrier) ok = true;
            if (!ok) {
                std::string list;
                for (size_t i = 0; i < rates.size(); ++i) { if (i) list += " / "; list += std::to_string(rates[i]); }
                std::lock_guard<std::mutex> lk(ps.mtx);
                ps.error = rates.empty()
                    ? ("设备独占支持列表为空（端点不可用或 24-bit 容器不被接受），无法确认 DirectSDM 所需的 DoP 载波 " +
                       std::to_string(carrier) + " Hz。")
                    : ("设备不支持 DirectSDM 所需的 DoP 载波 " + std::to_string(carrier) +
                       " Hz。设备支持：" + list);
                return false;
            }
        }

        ps.outRate = carrier;
        ps.outBits = 24;
        ps.total.store(frameCount);   // CUE 分轨：本区间的 DoP 帧数（不是整轨）
        ps.played.store(0);
        ps.startDb.store(0.0);
        ps.volDb.store(0.0);
        {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.rawVolumeLocked = true;
        }
        ps.gpu = false;
        ps.gpuConvUsed.store(false);   // 直通路径不会有卷积，显式归零（#8）
        ps.rgMode = "off";
        ps.rgAppliedDb = 0.0;
        ps.rgClipLimited = false;
        ps.rgSource = "directsdm:bypass";
        ps.rgNote = "DirectSDM 1-bit 直通，跳过 PCM 增益处理";

        // 信号链快照：DirectSDM 只有"源 → DoP → 设备"三环，如实写出来
        {
            std::string dev = "默认音频设备";
            if (p.backend == "naa") dev = p.naaHost.empty() ? "NAA 127.0.0.1:43210" : p.naaHost;
            else if (p.backend == "null") dev = "Null 输出（不出声）";
            // 1.1.2 AP-1.8（真机实测抓到）：这里原来传的是**空** deviceId，
            // 于是信号链与 PLAY 日志永远写"默认设备"的名字 —— 明明在 107 上播 DSD，
            // 记录里却是内置扬声器。诊断数据必须指向真实端点，否则排障会被带偏。
            else { std::string di; mac_find_dev(p.device, dev, di); }

            // 1.1.2 AP-1.8：直通分支也要带出传输与延迟事实（与 PCM 分支同源同口径）。
            // 只读 caps，不开流；AirPlay/共享端点已在入口被拒绝，这里只是记录。
            rta::platform::DeviceCaps dc;
            if (p.backend.empty() || p.backend == "coreaudio" || p.backend == "coreaudio-shared") {
                auto pr = rta::platform::create_audio_output();
                if (pr) dc = pr->caps(p.device);
            }

            const std::string bpState = isConvertedRate ? "no" : "direct";
            const std::string bpWhy = isConvertedRate
                ? ("DSD 速率转换 " + std::to_string(srcRateOrig) + "→" + std::to_string(actualRate) + " Hz（1-bit 调制变换）")
                : "DirectSDM：1-bit 直通，跳过 PCM 与调制";
            const std::string phaseDesc = isConvertedRate ? "DSD速率转换" : "逐位直通";
            const std::string phaseCode = isConvertedRate ? "convert" : "direct";
            const std::string noteDesc = isConvertedRate
                ? ("DSD 速率转换：" + std::to_string(srcRateOrig) + " Hz → " + std::to_string(actualRate) + " Hz（同族整数倍）")
                : "DirectSDM：1-bit 直通，跳过 PCM 与调制";

            std::ostringstream sig;
            sig << "{\"src\":\"" << jesc(file) << "\""
                << ",\"codec\":\"dsd\""
                << ",\"inRate\":" << srcRateOrig
                << ",\"inBits\":1"
                << ",\"inCh\":" << ch
                << ",\"dur\":" << (double)frameCount / (double)carrier   // CUE：本区间时长
                << ",\"cueStart\":" << p.cueStart
                << ",\"cueEnd\":" << p.cueEnd
                << ",\"fileDur\":" << (double)totalFrames / (double)carrier
                << ",\"note\":\"" << jesc(noteDesc) << "\""
                << ",\"outRate\":" << actualRate
                << ",\"outBits\":24"
                << ",\"outCh\":" << ch
                << ",\"carrier\":" << carrier
                << ",\"device\":\"" << jesc(dev) << "\""
                << ",\"deviceId\":\"" << jesc(p.device) << "\""
                << ",\"transport\":\"" << jesc(dc.transport) << "\""
                << ",\"sharedOnly\":" << (dc.sharedOnly ? "true" : "false")
                << ",\"latencyKnown\":" << (dc.latencyKnown ? "true" : "false")
                << ",\"latencyMs\":" << dc.latencyMs
                << ",\"latencySource\":\"" << jesc(dc.latencySource) << "\""
                << ",\"resample\":" << (isConvertedRate ? "true" : "false")
                << ",\"twoStage\":false,\"taps\":0,\"nominalTaps\":0,\"tapsPerPhase\":0,\"tapsPerInput\":0,\"stage1Taps\":0,\"stage2Taps\":0,\"actualTaps\":0"
                << ",\"filter\":\"" << (isConvertedRate ? "DsdRateConverter" : "DirectSDM") << "\""
                << ",\"phaseCode\":\"" << phaseCode << "\",\"phase\":\"" << phaseDesc << "\""
                << ",\"gpuAvailable\":false,\"shaper\":\"none\",\"loudness\":false"
                << ",\"volume\":0,\"buffer\":" << p.bufferMs
                << ",\"dsd\":" << p.dsd
                << ",\"dsdRate\":" << actualRate
                << ",\"modOrder\":" << (isConvertedRate ? dsdEffOrder : 0)
                << ",\"ispPeak\":0,\"ispOver\":0,\"preAtten\":0"
                << ",\"atten\":0,\"conv\":false,\"irGpu\":false"
                << ",\"gpuVendor\":\"\",\"gpuStatus\":\"\""
                << ",\"volRamp\":0,\"bits\":24,\"eq\":false"
                << ",\"directSdm\":" << (isConvertedRate ? "false" : "true")
                << ",\"bitPerfect\":\"" << bpState << "\""
                << ",\"bitPerfectWhy\":\"" << jesc(bpWhy) << "\""
                << ",\"rg\":\"off\",\"rgDb\":0,\"rgClip\":false,\"rgSource\":\"directsdm:bypass\",\"rgNote\":\"DirectSDM 1-bit 直通，跳过 PCM 增益处理\""
                << ",\"decodeMs\":" << dsdMs
                << ",\"ffmpegMs\":0"
                << ",\"wavReadMs\":0"
                << ",\"scanMs\":" << Library::instance().lastScanMs()
                << "}";
            recent_add(file, stem_or_self(file), "", "");
            play_log(std::string("PLAY v") + RLPLAYER_VERSION + " " + sig.str());
            meta_on_play(file);   // 播放触发元数据补全(设置可关;inFlight 去重,后台线程)
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.signal = sig.str();
            ps.bpState = bpState;
            ps.bpWhy = bpWhy;
            ps.resampleTwoStage = false;
            ps.resampleNominalTaps = 0;
            ps.resampleTapsPerInput = 0;
            ps.resampleTapsPerPhase = 0;
            ps.resampleStage1Taps = 0;
            ps.resampleStage2Taps = 0;
            ps.resampleActualTaps = 0;
            if (isConvertedRate) {
                ps.info = "DSD 速率转换：DSD 源 " + std::to_string(srcRateOrig) + " Hz → " +
                          std::to_string(actualRate) + " Hz → DoP " + std::to_string(carrier) + " Hz";
            } else {
                ps.info = "DirectSDM：DSD 源 " + std::to_string(actualRate) + " Hz → DoP " +
                          std::to_string(carrier) + " Hz（跳过调制，逐位直通）";
            }
        }
        // F-5 自证（DirectSDM 分支）：1-bit 直通**没有调制器参与** ⟹ modFamily 必须为空、
        // modOrder = 0（上游 261025-02 #5 同款口径：native 直通 modOrder=0）。
        // ★ 这里刻意不写 "native"：mac 的 DirectSDM 仍然是 DoP 装箱送 CoreAudio，
        //   不是 ASIO 原生 1-bit 通道（那种通路在 mac 不存在，见 /api/play 的 dsdnative 门）。
        // dsd 档位按实际 1-bit 位率反推（actualRate / 44100 或 /48000），dsdRate = 实际位率本身，
        // carrierRate = DoP 载波 = actualRate/16 —— 三个数一起给，用户才能分辨"384000 是载波"。
        {
            uint32_t lvl = 0;
            if (actualRate && actualRate % 48000u == 0) lvl = actualRate / 48000u;
            else if (actualRate && actualRate % 44100u == 0) lvl = actualRate / 44100u;
            set_out_format_state(out_mode_of_backend(p.backend).c_str(),
                                 (int)lvl, actualRate, carrier,
                                 std::string(), (isConvertedRate ? dsdEffOrder : 0),
                                 (isConvertedRate ? "dsd" : std::string()));
        }

        auto sink = make_sink(p);
        auto* ca = dynamic_cast<CoreAudioSink*>(sink.get());
        if (!sink->open(sink_opts(p), carrier, ch, 24)) {
            const bool isHogDenied = ca && (ca->last_error_class() == rta::platform::OutputError::DeviceBusy) && ca->hog_requested();
            if (isHogDenied) {
                rta::diag::Event e; e.evt = "io.hog_denied";
                e.set_stage(rta::diag::Stage::Io);
                e.set_code(rta::diag::find_code("io.hog_denied"));
                e.str("device", p.device);
                e.str("reason", ca->ao_last_error());
                rta::diag::diag_emit(e);
            }
            std::lock_guard<std::mutex> lk(ps.mtx);
            if (ca) {
                ps.hogRequested.store(ca->hog_requested());
                ps.hogAcquired.store(ca->hog_acquired());
            }
            const bool langEn = ui_lang_en();
            const std::string errBody = ca ? ca->last_error_for_lang(langEn) : sink->last_error();
            ps.error = langEn ? ("Failed to open output backend: " + errBody)
                              : ("打开输出后端失败: " + errBody);
            return false;
        }
        ActiveSinkGuard sinkGuard(sink.get(), true);
        if (ca) {
            ps.hogRequested.store(ca->hog_requested());
            ps.hogAcquired.store(ca->hog_acquired());
        }
        if (!sink->start()) {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.hogRequested.store(false);
            ps.hogAcquired.store(false);
            const bool langEn = ui_lang_en();
            const std::string errBody = ca ? ca->last_error_for_lang(langEn) : sink->last_error();
            ps.error = langEn ? ("Failed to start output: " + errBody)
                              : ("启动输出失败: " + errBody);
            sink->close();
            return false;
        }

        const size_t period = sink->buffer_frames() ? sink->buffer_frames() : 4096;
        std::vector<int32_t> pend;
        size_t pendFrames = 0, posFrames = frameBase, played = 0;
        bool pausedNow = false, eos = false;
        int  timeouts = 0;
        auto lastLog = std::chrono::steady_clock::now();
        rta::dsp::DopPackState packSt;      // 标记相位跨块保持；跳转时也不重置（避免出现 A,A）

        // 从 posFrames 处切 n 个 DoP 帧（n 个 16 位组）打包
        auto append = [&](size_t want) -> bool {
            if (posFrames >= frameEnd) return false;
            const size_t n = std::min(want, frameEnd - posFrames);
            DsdStream chunk;
            chunk.rate = actualRate;
            chunk.channels = ch;
            chunk.bits = (uint64_t)n * 16ull;
            chunk.data.resize((size_t)ch);
            for (int c = 0; c < ch; ++c)
                chunk.data[(size_t)c].assign(src.data[(size_t)c].begin() + (long long)(posFrames * 2),
                                             src.data[(size_t)c].begin() + (long long)((posFrames + n) * 2));
            std::vector<int32_t> packed;
            rta::dsp::dsd_to_dop(chunk, packed, packSt);
            pend.insert(pend.end(), packed.begin(), packed.end());
            pendFrames += n;
            posFrames += n;
            return true;
        };
        // 末尾补"合法的 DoP 静音帧"（0x55 交替）而不是全 0：
        // 全 0 样本的标记位是 0x00，接收端会判定"非法 DoP"并可能静音/报错。
        auto append_silence = [&](size_t n) {
            DsdStream chunk;
            chunk.rate = actualRate;
            chunk.channels = ch;
            chunk.bits = (uint64_t)n * 16ull;
            chunk.data.assign((size_t)ch, std::vector<uint8_t>(n * 2, 0x55));
            std::vector<int32_t> packed;
            rta::dsp::dsd_to_dop(chunk, packed, packSt);
            pend.insert(pend.end(), packed.begin(), packed.end());
            pendFrames += n;
        };

        while (!ps.stop.load()) {
            if (ps.pauseReq.load() != pausedNow) {
                pausedNow = ps.pauseReq.load();
                if (pausedNow) { sink->pause(); ps.paused.store(true); }
                else { sink->resume(); ps.paused.store(false); timeouts = 0; }
            }
            if (pausedNow) { std::this_thread::sleep_for(std::chrono::milliseconds(30)); continue; }

            const double sk = ps.seekReq.exchange(-1.0);
            if (sk >= 0.0) {
                // CUE 分轨：seek 比例是**区间内**的（0 = 本轨开头）⟹ 先算区间内偏移再加 frameBase
                const size_t rel = std::min(frameCount, (size_t)(sk * (double)frameCount + 0.5));
                posFrames = frameBase + rel;
                pend.clear(); pendFrames = 0; eos = false; timeouts = 0;
                played = rel;
                ps.played.store(played);
                continue;
            }

            while (!eos && pendFrames < period * 3) {
                if (!append(period)) { eos = true; break; }
                if (posFrames >= frameEnd) { eos = true; break; }
            }
            if (eos && pendFrames > 0 && pendFrames < period)
                append_silence(period - pendFrames);
            if (pendFrames == 0) {
                if (eos) break;
                sink->wait_event(20);
                continue;
            }

            ps.dbgPad.store(sink->last_pad());
            {
                const double full = (double)((int64_t)1 << 23);
                double pk = 0.0; long long cl = 0;
                for (size_t i = 0; i < pendFrames * (size_t)ch; ++i) {
                    const double a = std::fabs((double)pend[i]);
                    if (a > pk) pk = a;
                    if (a >= full - 0.5) ++cl;
                }
                g_dbgPeak.store(pk / full);
                if (cl) g_dbgClip.fetch_add(cl);
                const auto nowT = std::chrono::steady_clock::now();
                if (nowT - lastLog > std::chrono::seconds(5)) {
                    lastLog = nowT;
                    std::ostringstream ls;
                    ls << "STAT pos=" << (double)played / (double)carrier
                       << " rate=" << carrier << " pad=" << ps.dbgPad.load()
                       << " peak=" << g_dbgPeak.load() << " clip=" << g_dbgClip.load()
                       << " fpeak=" << sink->out_peak()   // 后端实际写出峰值（float 域）
                       << " w0=" << g_dbgW0.load() << " wr=" << g_dbgWr.load();
                    play_log(ls.str());
                }
            }
            sink->wait_event(20);
            const size_t w = sink->write_available(pend.data(), pendFrames);
            if (w > 0) {
                pend.erase(pend.begin(), pend.begin() + (long long)(w * (size_t)ch));
                pendFrames -= w;
                played += w;
                ps.played.store(played);
                timeouts = 0;
            } else if (pendFrames >= period) {
                // 手里有数据却 4 秒写不进去 ⟹ 设备异常。DoP 路径不回退共享（重采样会
                // 破坏 DoP 载波），但必须留下完整归因（2026-10-22 事故：静默 break
                // 导致 END pos=0 error=""）。
                if (++timeouts > 200) {
                    std::string devL = "默认音频设备", devId;
                    mac_find_dev(p.device, devL, devId);
                    std::ostringstream fs;
                    fs << "RENDERFAIL 设备流 " << (timeouts * 20 / 1000.0) << " 秒未接受数据（DirectSDM/DoP）"
                       << "（疑似虚拟声卡/独占模式不可用）"
                       << " last_pad=" << sink->last_pad()
                       << " 缓冲=" << period << "帧"
                       << " GetBuffer HRESULT=" << sink->last_gb_hr()
                       << " device=\"" << devL << "\""
                       << " id=" << (devId.empty() ? "(默认)" : devId)
                       << "。DoP/DSD 不能回退共享模式(共享会重采样破坏 DoP 载波),请改用独占可用的设备。";
                    play_log(fs.str());
                    { std::lock_guard<std::mutex> lk(ps.mtx); ps.error = fs.str(); }
                    break;
                }
            }
        }

        ps.paused.store(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(std::max(10, p.bufferMs)));   // 让设备把缓冲里最后一点放完
        {
            std::lock_guard<std::mutex> slk(g_activeSinkMtx);
            g_activeSink.store(nullptr);
            g_activeDop.store(false);
        }
        sink->close();
        // error 非空 = 上面的 RENDERFAIL/渲染失败路径，绝不能当"正常播完"返回 true
        //（否则队列线程会自动续播下一曲，把设备故障掩盖成正常切歌）。
        return !ps.stop.load() && ps.error.empty();
    } catch (const std::exception& e) {
        std::lock_guard<std::mutex> lk(ps.mtx);
        ps.error = std::string("DirectSDM 异常: ") + e.what();
    } catch (...) {
        std::lock_guard<std::mutex> lk(ps.mtx);
        ps.error = "DirectSDM 未知异常";
    }
    return false;
}

// ---------------- 设置文件里的 EQ/IR 兜底（2026-10-25 耳机 EQ "切了没变化" 修复 · 根因 3）----------------
// 为什么需要：前端 ADV.eq 来自 /api/settings 的**异步**加载。用户在它落地之前就点播放时，
// params() 带上来的是 eq= 空串 —— 于是"设置里明明选了 OPRA 预设，这一首却完全没上 EQ"，
// 用户听到的自然就是"切了没变化"。起播时按 rlplayer-settings.conf 兜底一次即可闭合这个窗口。
// 只读文件、只在 p.eqFile 为空时调用（正常路径零开销、零行为变化）。
static std::string settings_conf_value(const char* wantKey) {
    if (!wantKey || !*wantKey) return std::string();
    // 2026-11-16：同 conf_get —— 统一走持锁读取，写盘窗口里不会再读到半截文件。
    const auto conf = load_conf_map();
    const auto it = conf.find(wantKey);
    return it == conf.end() ? std::string() : it->second;
}

// ---------------- U12（2026-11-16）：1-bit SDM 输出拐点准入（保存 / 开流共用同一判定）----------------
// 语义照抄上游契约（唯一实现见 src/dsp/sdm_output_policy.h 头注释）：
//   · 只有「真 EC」豁免 corner 质量下限；判据是 corner < 100 kHz，不是只认 20/50k 两个样例；
//   · Chebyshev 优先（Chebyshev + ecCorrection 不豁免）；
//   · 拒绝绝不静默改写拐点 —— 拒绝就是拒绝。
// 为什么判在这里而不是在 SdmModulator 构造里 throw：dsd_rate_convert.h 被 cast/export 复用，
// 构造函数抛异常会污染那条路径。两处闸门（设置保存 / DoP 开流）共用下面这段判定，口径不许分叉。
//
// 未来状态口径（与 DoP 生产者里的 mcfg 逐字同源）：
//   modcut == 0 → 100 kHz（设置页文案「0 = 100」）；modcut > 0 → modcut * 1000 Hz；
//   负数 / 非有限值 → 原样交给准入判成 sdm.corner_invalid（绝不静默换成默认 100 kHz）。
// 2026-11-16（评审 P1）：闸门与生产者原来各写一套换算 —— 闸门把 0 → 100 kHz、
// 负数/NaN 原样交给准入（判 sdm.corner_invalid），生产者却用「>0 ? 值 : 100000」把
// 负数/NaN 静默当成默认。同一份配置在两个地方得到两种语义，正是「拐点口径分叉」。
// 现在只有这一个换算函数：0 → 100 kHz（设置页「0 = 默认」）；>0 → kHz→Hz；
// <=0/非有限 → 原样返回（调用方必须先过准入闸门，绝不在这里静默换默认值）。
static double cutoff_hz_from_modcut(double modCutKhz) {
    return (modCutKhz == 0.0) ? rta::dsp::kSdmOneBitCornerFloorHz : (modCutKhz * 1000.0);
}

// 1-bit（levels == 2）路径是否适用：AHM 由 SdmModulator 展开成 2^ahmBits 多电平，不经过 1-bit 准入。
static bool sdm_gate_applies_to_family(const std::string& modFamily) {
    return rta::dsp::parse_modulator_family(modFamily) != rta::dsp::ModulatorFamily::Ahm;
}

// 准入判定：族 + 有效 corner（Hz）。ecCorrection 与 DoP 的 mcfg 一致，恒 false。
static rta::dsp::SdmCornerAdmission sdm_gate_admission(const std::string& modFamily, double modCutKhz) {
    return rta::dsp::sdm_corner_admission(rta::dsp::parse_modulator_family(modFamily), false,
                                         cutoff_hz_from_modcut(modCutKhz));
}

// 给用户看的人话：POST 的 error 与 GET 的 sdm.note 共用同一句（两处口径不许分叉）。
// 以稳定子串（SDM_CORNER_QUALITY / SDM_CORNER_INVALID）开头，UI/日志按它匹配。
static std::string sdm_gate_human(const rta::dsp::SdmCornerAdmission& adm) {
    if (adm.admitted) return std::string();
    return adm.message +
           "。请把「噪声整形拐点」设为 100 kHz 及以上（或 0 = 默认 100 kHz），"
           "或把调制器族换成 EC（EC 族不吃 cutoff）";
}

// GET /api/settings 顶层 additive 的 sdm 快照：原生设置页的提示文案只认它（前端不写死 100000）。
static std::string sdm_status_json(const std::map<std::string, std::string>& kvs) {
    auto get = [&](const char* k) -> std::string {
        auto it = kvs.find(k);
        return it == kvs.end() ? std::string() : it->second;
    };
    const std::string famIn = get("modfamily");
    const double cutKhz = std::atof(get("modcut").c_str());
    const bool oneBit = sdm_gate_applies_to_family(famIn);
    rta::dsp::SdmCornerAdmission adm;   // 默认 admitted
    if (oneBit) adm = sdm_gate_admission(famIn, cutKhz);
    double cornerHz = cutoff_hz_from_modcut(cutKhz);
    if (!std::isfinite(cornerHz)) cornerHz = 0.0;   // JSON 不认 nan/inf；code 已说明值不成立
    std::ostringstream j;
    j << "{\"corner_hz\":" << cornerHz
      << ",\"one_bit\":" << (oneBit ? "true" : "false")
      << ",\"family\":\""
      << jesc(rta::dsp::modulator_family_name(rta::dsp::parse_modulator_family(famIn)))
      << "\""
      << ",\"admitted\":" << (adm.admitted ? "true" : "false")
      << ",\"code\":\"" << jesc(adm.code) << "\""
      << ",\"note\":\"" << jesc(sdm_gate_human(adm)) << "\""
      << ",\"policy\":\"sdm-corner-v1\"}";
    return j.str();
}

// EQ 路径"可用吗"：空串 = 明确不要 EQ（合法）；非空但读不到 = 用户还在逐字符输入 / 写错了。
// 用途只有一个：决定【要不要为它热重启播放】。少了这道闸，用户在设置页手打路径时
// 每敲一个字符都会 POST /api/settings，把正在播的歌反复重启 —— 那比"没变化"更糟。
static bool eq_path_usable(const std::string& path) {
    if (path.empty()) return true;
    { std::ifstream f(path); if (f) return true; }
    { std::ifstream f(path_in_exe_dir(path.c_str())); if (f) return true; }
    return false;
}

// ---------------- 起播定位（EQ 热重载用）----------------
// 把「从哪开始播」的比例翻译成 (生产者起点帧, 播放计数起点)。
// 纯函数（无 I/O、无全局状态）⟹ 可以被离线单测精确钉住（铁律 3：判据要能证明真东西）。
// 两者必须同源：只设 pos 不设 played 会变成"声音从 50% 起、进度条从 0 起"的自相矛盾。
struct StartPos { size_t pos = 0; size_t played = 0; };
static StartPos start_pos_for(double frac, size_t inFrames, size_t totalOut) {
    StartPos r;
    if (!(frac > 0.0) || frac >= 1.0 || inFrames == 0) return r;   // 默认：从头播
    r.pos = (size_t)(frac * (double)inFrames);
    if (r.pos >= inFrames) r.pos = inFrames - 1;
    r.played = (size_t)(frac * (double)totalOut);
    if (r.played > totalOut) r.played = totalOut;
    return r;
}

// ---------------- 大文件流式播放：数据源 + 块级过采样峰值扫描 ----------------
//
// 背景（2026-10-25 用户实测 user_ginshoku.dsf，384 s DSD64 / 271 MB）：
//   整曲预解码 read_dsd_native：4910 ms、PCM 缓冲 517 MB、解码瞬时峰值 1813 MB；
//   再叠加"整曲过采样峰值扫描"的 double 平面 1034 MB 与 2887 ms 扫描 ⟹ 起播前 8 s 无声音、峰值 2071 MB。
//   而管线本身的首块只要 18 ms（96k 输出 / GPU 升频）—— 卡的是解码与扫描，不是 DSP。
//
// 因此：解码后超过阈值（默认 200 MB，可配置）的 DSD 文件改走流式解码（DsdPcmStream），
// 峰值扫描改为逐块扫描（只保留一块的平面）；小文件仍走原来的整曲路径（行为不变）。
struct PlaySource {
    const rta::audio::AudioBuffer* mem = nullptr;                      // 非空 = 整曲在内存
    std::unique_ptr<rta::audio::DsdPcmStream> stream;      // 非空 = 流式解码
    uint32_t rate = 0;
    int      channels = 0;
    int      bits = 0;
    bool     isFloat = false;
    size_t   frames = 0;

    bool streaming() const { return stream != nullptr; }

    // 读 [pos, pos+n) 帧。整曲路径与原实现逐字节相同；流式路径向 DsdPcmStream 要。
    size_t read(size_t pos, size_t n, rta::audio::AudioBuffer& out) const {
        if (stream) return stream->read(pos, n, out);
        out.rate = mem->rate; out.channels = mem->channels; out.bits = mem->bits; out.isFloat = mem->isFloat;
        out.raw.clear();
        if (!mem || pos >= frames || n == 0) return 0;
        if (n > frames - pos) n = frames - pos;
        const size_t ch = (size_t)channels;
        out.raw.assign(mem->raw.begin() + (long long)(pos * ch),
                       mem->raw.begin() + (long long)((pos + n) * ch));
        return n;
    }
};

// 读 rlplayer-settings.conf 的单键（缺失返回 def）
static std::string conf_get(const std::string& key, const std::string& def) {
    // 2026-11-16：改走 load_conf_map（读侧与写锁互斥 + last-good 兜底），不再自己开 ifstream。
    const auto conf = load_conf_map();
    const auto it = conf.find(key);
    return it == conf.end() ? def : it->second;
}

// 用户可见错误文案与页面渲染共用同一份语言配置。
// 「界面语言」的真相源只有一个：state 目录里 rlplayer-settings.conf 的 lang
//（net/ui_page.h 的 read_conf_value / read_conf_lang_from_state 就是它，服务端渲染
//  data-lang 用的也是这一份），避免与页面采用不同语言优先级。
//
// 为什么单独包一层而不在各处直读：① 只在一处决定"缺省是中文"，绝不会两处口径漂移；
// ② 英文句是新增分支，读不到配置/配置没写 lang 时必须**保持既有中文文案逐字不变**
//   （翻译不能变成一次静默的体验变更）。
static bool ui_lang_en() {
    return rta::net::read_conf_lang_from_state() == "en";
}

// 每次播放开始时把「大文件流式」策略刷成配置值：
//   stream_threshold_mb  解码后超过多少 MB 走流式（0 = 关闭流式，回到整曲预解码）
//   isp_prescan_sec      流式播放的峰值预扫窗口（秒）—— 整曲扫描等于再解一遍，不划算
static void apply_stream_settings() {
    auto& s = rta::audio::big_file_stream_settings();
    const double mb = std::atof(conf_get("stream_threshold_mb", "200").c_str());
    const double win = std::atof(conf_get("isp_prescan_sec", "20").c_str());
    s.enabled = (mb > 0.0);
    s.thresholdMb = (mb > 0.0) ? mb : 200.0;
    s.ispPrescanSec = (win > 0.0) ? win : 20.0;
    // 每次播放都落一行：出问题时"这次用的是哪套阈值"不该靠猜（阈值可配置，必须能自证）
    char b[200];
    std::snprintf(b, sizeof(b), "STREAMCFG enabled=%d threshold_mb=%.0f isp_prescan_sec=%.0f",
                  (int)s.enabled, s.thresholdMb, s.ispPrescanSec);
    play_log(b);
}

// ============================================================================
// 官方推荐预设（2026-10-25 用户钦定，2026-10-26 扩为四档）：自动探测硬件能力 → 一键把设置调到对应目标
//
// 三条硬纪律：
//   ① **只读探测**：macOS 走 probe_rates_cached（CoreAudio AudioObjectGetPropertyData，
//      不开流、不接管设备、不抢占 Hog mode）。日志留一行 PRESET_CAPS 自证"只读"。
//   ② 决策全在 engine/preset_profiles.h 的纯函数里（离线单测 tests/test_preset_profiles.cpp）；
//      本块只做「探测 → 落盘 → JSON」，一行决策逻辑都不重复写，避免两处口径漂移。
//   ③ 探测失败/未知一律保守降级，并把原因写进 notes（绝不静默假装支持）。
//   ⚠️ macOS 事实：mac 没有原生 DSD 驱动通道（ASIO/WASAPI 专属），DSD 档走 DoP；
//      无 DoP 载波能力时明确降级为 PCM 并在 notes 里说明（上游同款语义）。
// ============================================================================

// 探测当前设置下的输出设备能力（只读）。
// backend=upnp 或正在进行投放会话时，只探测当前选中的 UPnP/DLNA 渲染器（或 AirPlay 目标）能力，
// 不回落也不调用本地 CoreAudio 端点探测；本地后端才查询 CoreAudio，dsdNative 恒为 false。
// DSD 支持完全取决于设备是否有足够高的 PCM 采样率以承载 DoP（DSD64: 176.4k, DSD128: 352.8k, DSD256: 705.6k, DSD512: 1.4112M）。
struct PresetUpnpProbeHook {
    bool active = false;
    bool ok = true;
    std::string friendlyName;
    std::string sink;
    std::string error;
};
static PresetUpnpProbeHook g_presetUpnpHook;
static std::atomic<int> g_presetCoreAudioProbeCount{0};

static void probe_coreaudio_device_meta(const std::string& devId,
                                        std::string& nameOut,
                                        bool& airplayOut,
                                        bool& sharedOnlyOut) {
    nameOut.clear();
    airplayOut = false;
    sharedOnlyOut = false;
    CoreAudioProbeMockEntry mock;
    if (lookup_coreaudio_mock_entry(devId, mock)) {
        nameOut = mock.name;
        airplayOut = mock.airplay;
        sharedOnlyOut = mock.sharedOnly || mock.airplay;
        return;
    }
    for (const auto& d : mac_enum_devices()) {
        if (devId.empty() ? d.isDefault : d.id == devId) {
            nameOut = d.name;
            break;
        }
    }
    auto out = rta::platform::create_audio_output();
    if (out) {
        const auto dc = out->caps(devId);
        airplayOut = (dc.transport == "airplay");
        sharedOnlyOut = dc.sharedOnly || airplayOut;
    }
}

static void apply_upnp_sink_caps(const std::string& sinkStr, rta::engine::DeviceCaps& c) {
    const auto sinkFormats = rta::net::parse_sink_formats(sinkStr);
    std::vector<uint32_t> rates;
    std::vector<uint32_t> dopRates;
    int maxBits = 0;
    for (const auto& f : sinkFormats) {
        if (f.rate == 0) continue;
        rates.push_back(f.rate);
        if (f.bits > maxBits) maxBits = f.bits;
        if (f.bits == 0 || f.bits >= 24) dopRates.push_back(f.rate);
    }
    std::sort(rates.begin(), rates.end());
    rates.erase(std::unique(rates.begin(), rates.end()), rates.end());
    std::sort(dopRates.begin(), dopRates.end());
    dopRates.erase(std::unique(dopRates.begin(), dopRates.end()), dopRates.end());
    c.rates = std::move(rates);
    c.maxRate = c.rates.empty() ? 0u : c.rates.back();
    if (maxBits > 0) c.bits = maxBits;
    c.dopMax = rta::engine::preset_dop_max_from_rates(dopRates);
    c.dop = !c.dopMax.empty();
}

static void probe_upnp_renderer_caps(const std::string& upnpDev,
                                     int defaultBits,
                                     rta::engine::DeviceCaps& c) {
    c.backend = "upnp";
    c.rates.clear();
    c.maxRate = 0;
    c.dsdNative = false;
    c.dsdNativeMax.clear();
    c.dop = false;
    c.dopMax.clear();
    c.exclusive = false;
    c.bits = defaultBits;
    c.deviceName.clear();
    c.probeNote.clear();

    PresetUpnpProbeHook hook;
    {
        std::lock_guard<std::mutex> lk(g_presetProbeHookMtx);
        hook = g_presetUpnpHook;
    }
    if (hook.active) {
        c.deviceName = hook.friendlyName;
        if (!hook.ok) {
            c.probeNote = hook.error.empty()
                ? std::string("UPnP 渲染器探测失败（能力未知）")
                : hook.error;
            return;
        }
        apply_upnp_sink_caps(hook.sink, c);
        if (c.rates.empty()) {
            c.probeNote = hook.error.empty()
                ? std::string("UPnP 渲染器未声明支持的 WAV/PCM 采样率（能力未知）")
                : hook.error;
        } else if (c.deviceName.empty()) {
            c.deviceName = "UPnP 渲染器";
        }
        return;
    }

    if (rta::net::CastManager::is_airplay_dev(upnpDev)) {
        c.backend = "airplay";
        std::string host;
        uint16_t port = 5000;
        rta::net::CastManager::parse_airplay_dev(upnpDev, host, port);
        {
            std::lock_guard<std::mutex> lk(g_activeCastMtx);
            const auto it = g_cachedApNameByLoc.find(upnpDev);
            if (it != g_cachedApNameByLoc.end() && !it->second.empty()) {
                c.deviceName = it->second;
            }
        }
        if (c.deviceName.empty()) c.deviceName = host.empty() ? std::string("AirPlay") : host;
        c.rates = {44100u};
        c.maxRate = 44100u;
        c.bits = 16;
        c.dop = false;
        c.dopMax.clear();
        c.probeNote = "AirPlay 固定 44.1 kHz / 16 bit ALAC 传输，不支持本机 PCM/DSD 升频";
        return;
    }

    if (upnpDev.empty()) {
        c.probeNote = "未选择 UPnP 渲染器：请在「输出」中选择目标网络播放器";
        return;
    }

    rta::net::UpnpDevice targetDev;
    bool resolved = false;
    {
        std::lock_guard<std::mutex> lk(g_activeCastMtx);
        const auto it = g_cachedUpnpByKey.find(upnpDev);
        if (it != g_cachedUpnpByKey.end()) {
            targetDev = it->second;
            resolved = true;
        }
    }

    if (upnpDev.rfind("http://", 0) == 0 || upnpDev.rfind("https://", 0) == 0) {
        targetDev.location = upnpDev;
        const size_t sp = upnpDev.find("//");
        if (sp == std::string::npos) {
            c.probeNote = "UPnP 渲染器地址格式无效：" + upnpDev;
            return;
        }
        const size_t slash = upnpDev.find('/', sp + 2);
        const std::string hostport = upnpDev.substr(sp + 2, (slash == std::string::npos ? upnpDev.size() : slash) - (sp + 2));
        const std::string descPath = (slash == std::string::npos) ? std::string("/") : upnpDev.substr(slash);
        if (!hostport.empty() && hostport.front() == '[') {
            const size_t rb = hostport.find(']');
            if (rb != std::string::npos) {
                targetDev.host = hostport.substr(1, rb - 1);
                const size_t colon = hostport.find(':', rb + 1);
                targetDev.port = (colon == std::string::npos) ? 80 : std::atoi(hostport.substr(colon + 1).c_str());
            }
        } else {
            const size_t colon = hostport.find(':');
            targetDev.host = (colon == std::string::npos) ? hostport : hostport.substr(0, colon);
            targetDev.port = (colon == std::string::npos) ? 80 : std::atoi(hostport.substr(colon + 1).c_str());
        }
        if (targetDev.port <= 0) targetDev.port = 80;
        std::string xml;
        if (!rta::net::upnp_detail::http_get(targetDev.host, targetDev.port, descPath, xml, targetDev.ifindex, 300)) {
            c.probeNote = "UPnP 渲染器描述文件读取失败（设备离线或不可达）：" + upnpDev;
            return;
        }
        targetDev.name = rta::net::upnp_detail::xml_tag(xml, "friendlyName");
        if (targetDev.name.empty()) targetDev.name = rta::net::upnp_detail::xml_tag(xml, "modelName");
        targetDev.model = rta::net::upnp_detail::xml_tag(xml, "modelName");
        targetDev.udn = rta::net::upnp_detail::xml_tag(xml, "UDN");
        targetDev.control = rta::net::upnp_detail::extract_service_control_url(xml, "AVTransport");
        if (targetDev.control.empty()) targetDev.control = rta::net::upnp_detail::xml_tag(xml, "controlURL");
        targetDev.controlConnection = rta::net::upnp_detail::extract_service_control_url(xml, "ConnectionManager");
        targetDev.controlRendering = rta::net::upnp_detail::extract_service_control_url(xml, "RenderingControl");
        resolved = true;
    } else if (!resolved) {
        const auto devs = rta::net::CastManager::instance().get_devices(false);
        cache_discovered_cast_devices(devs, {});
        const std::string qLow = rta::net::cast_lower_str(upnpDev);
        for (const auto& d : devs) {
            if (d.location == upnpDev || d.udn == upnpDev ||
                rta::net::cast_lower_str(d.name).find(qLow) != std::string::npos ||
                rta::net::cast_lower_str(d.model).find(qLow) != std::string::npos ||
                d.host.find(upnpDev) != std::string::npos) {
                targetDev = d;
                resolved = true;
                break;
            }
        }
    }

    if (!resolved) {
        c.probeNote = "未找到 UPnP 渲染器（请重新发现并选择目标设备）：" + upnpDev;
        return;
    }

    c.deviceName = !targetDev.name.empty() ? targetDev.name
                 : (!targetDev.host.empty() ? targetDev.host : upnpDev);
    const std::string cmUrl = targetDev.connection_manager_url();
    if (cmUrl.empty()) {
        c.probeNote = "UPnP 渲染器未声明 ConnectionManager 服务，无法探测支持格式";
        return;
    }
    rta::net::UpnpControlClient client(targetDev.av_transport_url(),
                                       cmUrl,
                                       targetDev.rendering_control_url(),
                                       targetDev.ifname);
    const auto proto = client.get_protocol_info();
    if (!proto.ok) {
        const std::string errMsg = proto.error.str();
        c.probeNote = "UPnP 渲染器 GetProtocolInfo 失败" +
                      (errMsg.empty() ? std::string() : ("：" + errMsg));
        return;
    }
    apply_upnp_sink_caps(proto.sink, c);
    if (c.rates.empty()) {
        c.probeNote = "UPnP 渲染器未声明支持的 WAV/PCM 采样率（能力未知）";
    }
}

static rta::engine::DeviceCaps preset_probe_caps(bool force = false, std::string* probeKeyOut = nullptr) {
    using rta::engine::DeviceCaps;
    DeviceCaps c;
    const std::string savedBackend = conf_get("backend", "");
    int ch = std::atoi(conf_get("channels", "0").c_str());
    if (ch <= 0) ch = 2;
    int bits = std::atoi(conf_get("bits", "0").c_str());
    if (bits <= 0) bits = 24;
    c.channels = ch;
    c.bits = bits;

    const std::string normBe = normalize_backend_id(savedBackend);
    const auto castSt = rta::net::CastManager::instance().get_state();
    const bool castSessionActive = g_upnpPlayer.load() || castSt.running;
    if (normBe == "upnp" || castSessionActive) {
        std::string upnpDev = conf_get("upnpdev", "");
        if (castSessionActive) {
            const std::string activeDev = get_active_cast_dev();
            if (!activeDev.empty()) upnpDev = activeDev;
            else if (upnpDev.empty() && !castSt.device.empty()) upnpDev = castSt.device;
        }
        if (probeKeyOut) *probeKeyOut = std::string("upnp|") + conf_get("device", "") + "|" + upnpDev;
        probe_upnp_renderer_caps(upnpDev, bits, c);   // UPnP 每次都真实探测（不走进程内缓存）
        return c;
    }

    const std::string devId = conf_get("device", "");
    const std::string effNormBe = normBe.empty() ? std::string("coreaudio") : normBe;
    c.backend = savedBackend.empty() ? "coreaudio" : savedBackend;
    g_presetCoreAudioProbeCount.fetch_add(1, std::memory_order_relaxed);
    if (probeKeyOut) *probeKeyOut = effNormBe + "|" + devId + "|" + conf_get("upnpdev", "");
    const auto rates = probe_rates_cached(devId, bits, ch, "PRESET_CAPS", 3, !force);
    std::string caName;
    bool devAirPlay = false;
    bool devSharedOnly = false;
    probe_coreaudio_device_meta(devId, caName, devAirPlay, devSharedOnly);
    c.rates = rates;
    c.maxRate = rates.empty() ? 0u : rates.back();
    const bool isSharedOrOffline = (effNormBe == "coreaudio-shared" || effNormBe == "naa" || effNormBe == "null");
    c.dsdNative = false;                       // macOS 没有 ASIO 原生 DSD 驱动通路
    c.dsdNativeMax.clear();
    c.deviceName = caName;
    if (c.deviceName.empty()) c.deviceName = devId.empty() ? std::string("默认音频设备") : devId;
    if (devAirPlay && !isSharedOrOffline) {
        c.backend = "airplay";
        c.exclusive = false;
        c.dop = false;
        c.dopMax.clear();
        c.probeNote = "AirPlay 设备仅支持系统共享输出，不支持独占 PCM/DSD 升频";
    } else if (isSharedOrOffline || devSharedOnly) {
        if (devSharedOnly && effNormBe == "coreaudio") c.backend = "coreaudio-shared";
        c.exclusive = false;
        c.dop = false;
        c.dopMax.clear();
    } else {
        c.exclusive = !rates.empty();
        c.dopMax = rta::engine::preset_dop_max_from_rates(rates);
        c.dop = !c.dopMax.empty();
    }
    if (rates.empty() && !devAirPlay) {
        c.probeNote = "CoreAudio 独占/支持率探测为空（端点被占用/禁用/不支持所选位深）：按能力未知处理";
    }
    if (!savedBackend.empty() && effNormBe != "coreaudio" && effNormBe != "coreaudio-shared") {
        c.probeNote += (c.probeNote.empty() ? std::string() : std::string("；")) +
                       "当前后端是「" + savedBackend + "」（非本地独占设备）：能力按 CoreAudio 默认端点报，"
                       "原生 DSD 恒为 false";
    }
    return c;
}

// 一行 PRESET_CAPS：探测结果必须能自证（后端/驱动/支持率/DSD 档/是否只读/降级原因）
static std::string preset_caps_line(const rta::engine::DeviceCaps& c) {
    std::string rates;
    for (size_t i = 0; i < c.rates.size(); ++i) {
        if (i) rates += ",";
        rates += std::to_string((unsigned long long)c.rates[i]);
    }
    std::string s = "PRESET_CAPS backend=" + c.backend + " device=\"" + c.deviceName + "\"" +
                    " rates=[" + rates + "]" +
                    " maxRate=" + std::to_string((unsigned long long)c.maxRate) +
                    " dsdNative=" + (c.dsdNative ? "1" : "0") +
                    " dsdNativeMax=" + (c.dsdNativeMax.empty() ? std::string("-") : c.dsdNativeMax) +
                    " dop=" + (c.dop ? "1" : "0") +
                    " dopMax=" + (c.dopMax.empty() ? std::string("-") : c.dopMax) +
                    " exclusive=" + (c.exclusive ? "1" : "0") +
                    " ch=" + std::to_string(c.channels) +
                    " bits=" + std::to_string(c.bits) +
                    " readonly=1";      // 只读：没有开流、没有建缓冲、没有改设备状态
    if (!c.probeNote.empty()) s += " note=\"" + c.probeNote + "\"";
    return s;
}

// 查询串 → k/v（GET/POST 的 path 都带 ?a=b&c=d）
static std::map<std::string, std::string> preset_query(const std::string& path) {
    std::map<std::string, std::string> kv;
    const size_t q = path.find('?');
    if (q == std::string::npos) return kv;
    std::istringstream is(path.substr(q + 1));
    std::string tok;
    while (std::getline(is, tok, '&')) {
        const size_t e = tok.find('=');
        if (e == std::string::npos) { kv[urlDecode(tok)] = std::string(); continue; }
        kv[urlDecode(tok.substr(0, e))] = urlDecode(tok.substr(e + 1));
    }
    return kv;
}

// 源信息：显式参数优先（?src=dsd&dsdlevel=256 / ?src=pcm&srcrate=96000&srcbits=24），
// 否则用"当前正在播的曲目 → 最近一次播放的文件"，都没有就按 PCM 44.1k/16bit 规划并写明。
// 为什么 PCM 不去跑 ffprobe：为一个说明文字要几百毫秒，而 PCM 源只影响 note 与位深判据。
static rta::engine::SourceInfo preset_source_info(const std::map<std::string, std::string>& q,
                                                  std::string& note) {
    using rta::engine::SourceInfo;
    SourceInfo s;
    auto get = [&q](const std::string& k) -> std::string {
        const auto it = q.find(k);
        return it == q.end() ? std::string() : it->second;
    };
    const std::string kind = get("src");
    const std::string dsdLevel = get("dsdlevel");
    const std::string srcRate = get("srcrate");
    const std::string srcBits = get("srcbits");
    s.isStream = (get("stream") == "1" || get("stream") == "true");

    if (kind == "dsd" || !dsdLevel.empty() || get("dsd") == "1") {
        s.isDsd = true;
        s.srcBits = 1;
        int lvl = rta::engine::dsd_level_from_name(dsdLevel);
        if (lvl == 0 && !srcRate.empty()) {
            lvl = rta::engine::dsd_level_of_bitrate((uint32_t)std::atoll(srcRate.c_str()));
        }
        s.srcRate = (lvl > 0) ? (uint32_t)(44100 * lvl) : 2822400u;
        note = "源按参数指定为 DSD（" + std::to_string((unsigned long long)s.srcRate) + " Hz）";
        return s;
    }
    if (kind == "pcm") {
        s.isDsd = false;
        s.srcRate = srcRate.empty() ? 44100u : (uint32_t)std::atoll(srcRate.c_str());
        if (s.srcRate == 0) s.srcRate = 44100u;
        s.srcBits = srcBits.empty() ? 16 : std::atoi(srcBits.c_str());
        if (s.srcBits <= 0) s.srcBits = 16;
        note = "源按参数指定为 PCM（" + std::to_string((unsigned long long)s.srcRate) + " Hz / " +
               std::to_string(s.srcBits) + " bit）";
        return s;
    }

    std::string file;
    {
        std::lock_guard<std::mutex> lk(g_ps.mtx);
        file = g_ps.current;
    }
    if (file.empty()) file = g_params.file;
    if (!file.empty()) {
        const std::string ext = rta::audio::lowerExt(file);
        if (ext == ".dsf" || ext == ".dff") {
            try {
                const DsdInfo info = probe_dsd(file);
                if (info.rate > 0) {
                    s.isDsd = true;
                    s.srcBits = 1;
                    s.srcRate = info.rate;
                    note = "源取自当前曲目（" + ext + "，DSD " +
                           std::to_string((unsigned long long)info.rate) + " Hz）";
                    return s;
                }
            } catch (...) {
                // 读不了文件头就按 DSD64 —— 下面统一写 note
            }
            s.isDsd = true;
            s.srcBits = 1;
            s.srcRate = 2822400u;
            note = "源取自当前曲目（" + ext + "），但位率读取失败：按 DSD64 处理";
            return s;
        }
        s.isDsd = false;
        s.srcRate = 44100u;
        s.srcBits = 16;
        note = "源取自当前曲目（PCM：" + ext + "），未重解码：按 44.1k/16bit 规划（只影响说明文字）";
        return s;
    }
    s.isDsd = false;
    s.srcRate = 44100u;
    s.srcBits = 16;
    note = "未指定源（无 ?src= 参数、也没有当前曲目）：按 PCM 44.1k/16bit 规划";
    return s;
}

// 合并写 rlplayer-settings.conf（与 /api/settings 的 POST 同一套语义：先读全量、覆盖本次的键、
// 再整体写回）。绝不 trunc + 只写本次的键 —— 那样会把 backend/device 等其余设置清空
//（2026-10-23 的真实事故，见 /api/settings 处的注释）。
static bool preset_write_conf(const std::map<std::string, std::string>& kv, std::string& err) {
    // 2026-11-16：与 /api/settings 的 POST 走**同一个写入器**（同一把递归互斥 + 原子替换）。
    // 原来这里自己实现一遍「读全量 → 合并 → trunc 写回」，等于给并发丢键开了第二个入口：
    // 预设应用与设置页同时保存时，两边各自读旧态整份写回，后写者抹掉前者的键。
    return conf_merge_write(kv, err);
}

// GET /api/preset/caps → 设备能力（字段与界面约定一致，多带 notes 便于排查）
static std::string preset_caps_json(bool force = false) {
    std::string probeKey;
    const rta::engine::DeviceCaps c = preset_probe_caps(force, &probeKey);
    play_log(preset_caps_line(c));
    const bool castActive = g_upnpPlayer.load() || rta::net::CastManager::instance().get_state().running;
    std::ostringstream j;
    j << "{\"ok\":true,\"device\":{\"name\":\"" << jesc(c.deviceName) << "\""
      << ",\"backend\":\"" << jesc(c.backend) << "\""
      << ",\"rates\":[";
    for (size_t i = 0; i < c.rates.size(); ++i) {
        if (i) j << ",";
        j << c.rates[i];
    }
    j << "]"
      << ",\"maxRate\":" << c.maxRate
      << ",\"dsdNative\":" << (c.dsdNative ? "true" : "false")
      << ",\"dsdNativeMax\":\"" << jesc(c.dsdNativeMax) << "\""
      << ",\"dop\":" << (c.dop ? "true" : "false")
      << ",\"dopMax\":\"" << jesc(c.dopMax) << "\""
      << ",\"exclusive\":" << (c.exclusive ? "true" : "false")
      << ",\"channels\":" << c.channels
      << ",\"bits\":" << c.bits
      << "},\"readonly\":true,\"castActive\":" << (castActive ? "true" : "false")
      << ",\"probeKey\":\"" << jesc(probeKey) << "\""
      << ",\"probeBackend\":\"" << jesc(normalize_backend_id(conf_get("backend", ""))) << "\""
      << ",\"probeUpnpDev\":\"" << jesc(conf_get("upnpdev", "")) << "\""
      << ",\"refresh\":" << (force ? "true" : "false")
      << ",\"castCeiling\":" << get_cast_upsample_ceiling()
      << ",\"probeNote\":\"" << jesc(c.probeNote) << "\",\"notes\":[";
    if (!c.probeNote.empty()) j << "\"" << jesc(c.probeNote) << "\"";
    j << "]}";
    return j.str();
}

static void peq_load_current();
static bool peq_save_current(const rta::dsp::PeqSettings& s);

// 读取已保存音量（[-120, +20] dB），缺失或非法时回落 -60 dB（铁律 1：默认不可闻）
static double saved_volume_setting() {
    std::lock_guard<std::recursive_mutex> lk(conf_mutex());
    const auto conf = load_conf_map();
    auto it = conf.find("volume");
    if (it != conf.end() && !it->second.empty()) {
        double db = -60.0;
        if (parse_num_strict(it->second, db) && db >= -120.0 && db <= 20.0) {
            return db;
        }
    }
    return -60.0;
}

// POST /api/preset/apply?profile=bitperfect|pcm|dsd|pcm2dsd
// 成功：{"ok":true,"profile":…,"applied":{…},"notes":[…]}；参数非法或写盘失败：400 + {"ok":false,"error":…}
static void invalidate_prefetch_cache();
static std::string preset_apply_json(const std::string& path) {
    using namespace rta::engine;
    const std::map<std::string, std::string> q = preset_query(path);
    const auto itProf = q.find("profile");
    const std::string profStr = (itProf == q.end()) ? std::string() : itProf->second;
    PresetProfile prof = PresetProfile::Pcm;
    if (!preset_profile_parse(profStr, prof)) {
        rta::net::webui_set_status(400);
        // 2026-10-26 第 4 档：错误文案必须把 pcm2dsd 列出来，否则前端只能猜
        return std::string("{\"ok\":false,\"error\":\"profile 非法（只接受 bitperfect / pcm / dsd / pcm2dsd）：") +
               jesc(profStr) + "\"}";
    }
    // Volume is global and changes only through an explicit volume control.
    const bool keepVolume = true;
    const bool stoppedOnly = q.count("require_stopped") && q.at("require_stopped") == "1";
    if (stoppedOnly) {
        if (g_ps.playing.load() || g_ps.paused.load() || g_upnpPlayer.load()) {
            rta::net::webui_set_status(409);
            return "{\"ok\":false,\"error\":\"请先停止播放，再应用播放方式\"}";
        }
    }
    const DeviceCaps caps = preset_probe_caps();
    play_log(preset_caps_line(caps));
    std::string srcNote;
    const SourceInfo src = preset_source_info(q, srcNote);
    PresetSettings s = plan_preset(prof, caps, src);
    if (keepVolume) s.volumeDb = saved_volume_setting();
    const auto preserve = q.find("preserve_processing");
    if (prof != PresetProfile::BitPerfect && preserve != q.end() && preserve->second == "1") {
        s.clearEqIr = false;
    }
    const rta::engine::BitPerfectCheck bpCheck = rta::engine::check_bit_perfect(s, caps, src);

    // ---- 落盘（完整事务：清除会覆盖新预设的旧覆盖值）----
    std::map<std::string, std::string> kv;
    if (!keepVolume) kv["volume"] = "0";
    kv["ui_profile"]      = preset_profile_name(prof);
    kv["rate"]            = s.rate;
    kv["shaper"]          = s.shaper;
    kv["filter"]          = s.filter;
    // 1x 与 Nx 用同一个滤波器：否则 88.2k 以上的源会走另一套（用户以为预设生效了，其实没有）
    kv["filterNx"]        = "";
    kv["sdmfilt"]         = "";
    kv["sdmfiltnx"]       = "";
    // 清除会覆盖新 preset 的手动滤波参数
    kv["taps"]            = "0";
    kv["mintapsperinput"] = "0";
    kv["atten"]           = "0";
    kv["transition"]      = "0";
    kv["phase"]           = "";
    kv["dsd"]             = std::to_string(s.dsd);
    kv["directsdm"]       = s.directSdm ? "1" : "0";
    // 调制参数使用安全默认值（不盲目清 0，避免触发 SDM 1-bit 拐点准入闸门错误）
    kv["modfamily"]       = !s.modFamily.empty() ? s.modFamily : std::string("dsd");
    kv["modorder"]        = (s.modOrder > 0) ? std::to_string(s.modOrder) : std::string("5");
    kv["modcut"]          = "0";   // 0 = 100 kHz 默认拐点（通过 SDM 准入）
    kv["moddith"]         = "-1";  // <0 = 默认 0.01
    kv["oobgain"]         = "5";
    kv["ahmbits"]         = "8";
    kv["dsdkind"]         = "fir";
    kv["dsdconv"]         = "narrow";
    kv["dsd2stage"]       = "1";
    if (prof != PresetProfile::BitPerfect) {
        kv["twostage"] = "0";                    // poly-sinc-tight-lp 自带 twoStage=false
    }
    if (s.clearEqIr) {
        kv["eq"]                 = "";
        kv["ir"]                 = "";
        kv["irgpu"]              = "0";
        kv["loudness"]           = "0";
        kv["trim"]               = "0,0,0,0,0,0,0,0";
        // 清除 ReplayGain 与 OPRA 残留
        kv["rg.mode"]            = "off";
        kv["rg_mode"]            = "off";
        kv["rgmode"]             = "off";
        kv["rg"]                 = "off";
        kv["rg.preamp"]          = "0.0";
        kv["rg_preamp"]          = "0.0";
        kv["rgpreamp"]           = "0.0";
        kv["preamp"]             = "0.0";
        kv["opraproduct"]        = "";
        kv["oprapreset"]         = "";
        kv["opravendor"]         = "";
        // 预衰减：只有原音直通关掉 ISP 扫描（否则 ④预衰减一条永远不成立）；
        // 升频/DSD 档保留 ISP —— 它挡的是过采样峰值削波，与"清空 EQ/IR"是两件事。
        kv["isp"]                = (prof == PresetProfile::BitPerfect) ? "0" : "1";
        if (!g_peq) peq_load_current();
        if (g_peq) {
            auto peq = g_peq->settings();
            peq.bypass = true;
            if (!peq_save_current(peq)) {
                rta::net::webui_set_status(400);
                return "{\"ok\":false,\"error\":\"无法保存 PEQ 旁路；预设未应用\"}";
            }
            g_peq->set_settings(peq);
        }
    }
    std::string werr;
    if (!preset_write_conf(kv, werr)) {
        rta::net::webui_set_status(400);
        return std::string("{\"ok\":false,\"error\":\"写入设置失败：") + jesc(werr) + "\"}";
    }
    // 同步内存参数快照（不热重启当前正在播放的曲目）
    {
        PlayParams gp = params_snapshot();
        if (!keepVolume) gp.volume = 0.0;
        gp.rate = s.rate;
        gp.shaper = s.shaper;
        gp.filter = s.filter;
        gp.filterNx.clear();
        gp.sdmFilter.clear();
        gp.sdmFilterNx.clear();
        gp.taps = 0;
        gp.minTapsPerInput = 0;
        gp.atten = 0.0;
        gp.transition = 0.0;
        gp.phase.clear();
        gp.dsd = s.dsd;
        gp.directSdm = (s.directSdm != 0);
        gp.modFamily = kv["modfamily"];
        gp.modOrder = std::atoi(kv["modorder"].c_str());
        gp.modCutoff = 0.0;
        gp.modDither = -1.0;
        gp.oobGain = 5.0;
        gp.ahmBits = 8;
        gp.dsdKind = "fir";
        gp.dsdConv = "narrow";
        gp.dsd2Stage = true;
        if (prof != PresetProfile::BitPerfect) gp.twoStage = false;
        if (s.clearEqIr) {
            gp.eqFile.clear();
            gp.convIr.clear();
            gp.convGpu = false;
            gp.loudness = false;
            for (int i = 0; i < 8; ++i) gp.trim[i] = 0.0;
            gp.rgMode = "off";
            gp.rgPreamp = 0.0;
            gp.isp = (prof != PresetProfile::BitPerfect);
        }
        params_store(gp);
        invalidate_prefetch_cache();
    }

    // ---- 说明（决策 notes + 落盘事实）----
    std::vector<std::string> notes;
    if (!srcNote.empty()) notes.push_back(srcNote);
    for (const auto& n : s.notes) notes.push_back(n);
    if (s.minTapsPerInput > 0) {
        notes.push_back("minTapsPerInput=" + std::to_string(s.minTapsPerInput) +
                        " 与 poly-sinc-tight-lp 预设对齐（手动 taps/mintapsperinput 覆盖已清 0，避免把单相地板当成标称总抽头预算）");
    }
    if (!s.clearEqIr) {
        notes.push_back("已保留用户 EQ、IR 校正、PEQ 与声道增益");
    } else {
        notes.push_back("已清空 EQ/IR/PEQ旁路/等响度/每声道增益/RG/OPRA 残留" +
                        std::string(prof == PresetProfile::BitPerfect ? "，并关闭 ISP 预衰减" : ""));
    }

    const bool packNative = conf_get("dsdnative", "0") == "1";
    const std::string packing = packNative ? "native" : "dop";

    play_log("PRESET_APPLY profile=" + std::string(preset_profile_name(prof)) +
             " rate=" + s.rate + " filter=" + (s.filter.empty() ? std::string("-") : s.filter) +
             " tapsPerInput=" + std::to_string(s.minTapsPerInput) +
             " dsd=" + std::to_string(s.dsd) +
             " modfamily=" + kv["modfamily"] +
             " modorder=" + kv["modorder"] +
             " shaper=" + s.shaper + " volume=" + std::to_string(s.volumeDb) +
             " directsdm=" + std::to_string(s.directSdm) +
             " src=" + (src.isDsd ? "dsd" : "pcm") + "/" +
             std::to_string((unsigned long long)src.srcRate) +
             " notes=" + std::to_string(notes.size()));

    std::ostringstream j;
    j << "{\"ok\":true,\"profile\":\"" << preset_profile_name(prof) << "\",\"applied\":{"
      << "\"rate\":\"" << jesc(s.rate) << "\""
      << ",\"filter\":\"" << jesc(s.filter) << "\""
      << ",\"clearProcessing\":" << (s.clearEqIr ? "true" : "false")
      << ",\"filterNx\":\"\""
      << ",\"minTapsPerInput\":" << s.minTapsPerInput
      << ",\"dsd\":\"" << s.dsd << "\""
      << ",\"modfamily\":\"" << jesc(s.modFamily) << "\""
      << ",\"modorder\":" << s.modOrder
      << ",\"shaper\":\"" << jesc(s.shaper) << "\""
      << ",\"volume\":" << s.volumeDb
      << ",\"directsdm\":" << s.directSdm
      << ",\"packing\":\"" << packing << "\""
      << ",\"dsdNativeAvailable\":false"
      << ",\"dsdNativeMax\":\"\""
      << ",\"bitPerfectOk\":" << (bpCheck.ok ? "true" : "false")
      << ",\"bitPerfectViolations\":[";
    for (size_t i = 0; i < bpCheck.violations.size(); ++i) {
        if (i) j << ",";
        j << "\"" << jesc(bpCheck.violations[i]) << "\"";
    }
    j << "]}"
      << ",\"notes\":[";
    for (size_t i = 0; i < notes.size(); ++i) {
        if (i) j << ",";
        j << "\"" << jesc(notes[i]) << "\"";
    }
    j << "]}";

    // 预设已写盘 ⟹ 上次播放的 bit-perfect 结论不再代表当前配置。
    // 清零而不是硬写一个状态：此刻没有播放，任何 yes/no 都是编的（铁律 3）。
    {
        std::lock_guard<std::mutex> lk(g_ps.mtx);
        if (!g_ps.playing.load() && !g_ps.paused.load()) {
            g_ps.bpState.clear();
            g_ps.bpWhy.clear();
        }
    }

    return j.str();
}


// 块级过采样峰值扫描（4 相 × 8 抽头，与 dsp::detect_isp 同一个核、同一套边界规则）。
// 为什么不用 dsp::detect_isp(整曲 planes)：那要 2 声道 × 8 字节 × 帧数（384 s DSD64 = 1034 MB）。
// 这里按 256K 帧一块读源，块与块之间带 TAPS/2-1 = 3 帧真样本重叠，因此块内样本的插值
// 与整曲扫描逐位相同（块边界不用"复制端点"，只有文件首尾才钳位）。
struct BigIspScan {
    double peak = 0.0;
    double srcPeak = 0.0;
    long long over = 0;
    size_t scannedFrames = 0;
    bool   partial = false;
};
// fromFrame/limitFrames（2026-10-25 CUE 分轨）：只扫 [fromFrame, fromFrame+limitFrames)。
// 为什么必须带起点：cue 的每首虚拟曲目都该按**本轨**的峰值算预衰减，而不是拿整轨（可能 40 分钟）
// 的最高峰值去压一首 2 分钟的小品；顺带也把扫描耗时从"整轨"降到"本轨"。
// ⚠️ 边界代价（如实标注）：块内 4 相 8 抽头会读到区间首尾外各 half=3 帧的样本（与整曲扫描的
//    端点钳位同一规则），因此极值估计可能有 <3 帧的"越界取样"，对预衰减结论无实际影响。
static BigIspScan scan_isp_blocks(PlaySource& src, size_t fromFrame, size_t limitFrames, bool partial) {
    BigIspScan r;
    r.partial = partial;
    const auto& K = rta::dsp::isp_kernel();
    const int TAPS = (int)K[0].size();
    const int half = TAPS / 2 - 1;
    const int PH = (int)K.size();
    const size_t BLK = 1u << 18;          // 262144 帧/块
    const size_t total = src.frames;
    if (fromFrame > total) fromFrame = total;
    const size_t avail = total - fromFrame;
    if (limitFrames == 0 || limitFrames > avail) limitFrames = avail;
    const size_t endFrame = fromFrame + limitFrames;
    for (size_t a = fromFrame; a < endFrame; a += BLK) {
        const size_t b = std::min(endFrame, a + BLK);
        const size_t lo = (a > (size_t)half) ? a - (size_t)half : 0;
        const size_t hi = std::min(total, b + (size_t)half);
        rta::audio::AudioBuffer chunk;
        const size_t got = src.read(lo, hi - lo, chunk);
        if (got == 0) break;
        const int chn = chunk.channels;
        const size_t n = chunk.frames();
        std::vector<std::vector<double>> planes((size_t)chn, std::vector<double>(n));
        for (size_t i = 0; i < n; ++i)
            for (int c = 0; c < chn; ++c) {
                const double v = chunk.sample(i, c);
                planes[(size_t)c][i] = v;
                if (std::fabs(v) > r.srcPeak) r.srcPeak = std::fabs(v);
            }
        const size_t endInChunk = std::min(n, b - lo);
        for (size_t i = a - lo; i < endInChunk; ++i) {
            for (int c = 0; c < chn; ++c) {
                const auto& x = planes[(size_t)c];
                for (int p = 0; p < PH; ++p) {
                    double acc = 0.0;
                    for (int k = 0; k < TAPS; ++k) {
                        long long idx = (long long)i + k - half;
                        if (idx < 0) idx = 0;                       // 全局首端钳位（与整曲扫描一致）
                        if (idx >= (long long)n) idx = (long long)n - 1;
                        acc += K[(size_t)p][(size_t)k] * x[(size_t)idx];
                    }
                    const double v = std::fabs(acc);
                    if (v > r.peak) r.peak = v;
                    if (v > 1.0) ++r.over;
                }
            }
        }
        r.scannedFrames += (b - a);
    }
    return r;
}

// ---------------- 播放单曲 ----------------
// buf 若已含数据则直接使用（预解码命中），否则现场解码。
// 返回 true = 正常播完；false = 被打断或出错。
//
// sharedFallback（可选出参）：独占流 RENDERFAIL（设备持续不接受数据）且允许回退时置 true，
// 由 play_one 包装层决定是否以 wasapi-shared 重开整条播放；extraNote：回退重入时追加到
// note/ps.info/信号链的说明（"独占流无响应,已回退 CoreAudio 共享"）。
// 参数名用 pIn 而不是 p：函数体里会先做一次「EQ/IR 配置兜底」得到 pE，
// 然后 `const PlayParams& p = pE;` —— 让下面几百行原有的 p.* 全部自动用上兜底结果，
// 一个字符都不用改（改动面最小 = 回归面最小）。
// 信号链的「本次实际输出」：设备本身只支持共享 或 本次走了共享回退，都必须算共享。
// 抽成纯函数是为了能被离线判据钉住（否则回退后界面会再次声称「硬件独占」）。
static bool signal_shared_only(bool capsSharedOnly, const std::string& backend) {
    return capsSharedOnly || backend == "coreaudio-shared";
}
static const char* signal_out_mode(const std::string& backend) {
    return backend == "coreaudio-shared" ? "shared" : "exclusive";
}

static bool play_one_impl(const std::string& file, const PlayParams& pIn, rta::audio::AudioBuffer& buf,
                          bool* sharedFallback, const std::string& extraNote) {
    auto& ps = g_ps;
    {
        std::lock_guard<std::mutex> lk(ps.mtx);
        ps.bpInputsKnown = false;
    }
    rta::diag::Stage failureStage = rta::diag::Stage::Decode;
    play_log_rotate();
    g_dbgPeak.store(0.0);
    g_dbgClip.store(0);
    apply_dsd_src_settings(pIn);
    // F-5（2026-10-26）：每次本地播放先把"输出格式自证"复位成本曲的**已知起点**。
    // 不复位的话 /api/status 会把上一曲的 outMode/dsdRate 当成本次事实（同 ps.gpu 的教训）。
    // 起点 = 该后端对应的通道模式 + DSD/调制全零（本曲还没决定是否走 DSD）；
    // 真正走 DoP 的分支会在确定 dsdRate 与**实际生效阶数**之后再覆盖一次。
    // ⚠️ 这里在 DirectSDM 分支**之前**执行 —— play_one_direct 自己会再写一次更精确的值。
    reset_out_format_state(out_mode_of_backend(pIn.backend).c_str());
    // ---- 2026-10-25（耳机 EQ "切了没变化" · 根因 3）：EQ/IR 的配置兜底 ----
    // 只在 pIn 里为空时补，正常路径（前端已带上来）逐字节不变。
    // 为什么要兜底：见 settings_conf_value 的注释 —— ADV.eq 是异步加载的，
    // 起播早于它落地时本曲就会"完全没上 EQ"，用户听起来就是"切了没变化"。
    PlayParams pE = pIn;
    if (pE.eqFile.empty()) {
        const std::string confEq = settings_conf_value("eq");
        if (!confEq.empty() && eq_path_usable(confEq)) pE.eqFile = confEq;
    }
    if (pE.convIr.empty()) {
        const std::string confIr = settings_conf_value("ir");
        if (!confIr.empty() && eq_path_usable(confIr)) {
            pE.convIr = confIr;
            const std::string g = settings_conf_value("irgpu");
            if (!g.empty()) pE.convGpu = (g == "1");
        }
    }
    const PlayParams& p = pE;
    // ---- DirectSDM 判定：必须在解码之前（DSD256 整曲解成 PCM 要几百 MB）----
    // 不满足条件时把原因带到信号链里（不能只写 ps.info —— 紧接着 read_any 会覆盖它）
    std::string directNote;
    std::string bitNote;   // HF-01：位深回退说明（进信号链 JSON，PLAY 日志随之带出）
    // F-5：本次"实际输出 ≠ 用户请求"的中文原因汇总（进 /api/status 的 fallbackWhy）。
    // 与 bitNote 分开：bitNote 只记位深，这里记**所有**降级（共享混音率改写、换采样率、
    // 降位深、独占→共享回退），空串 = 没降级。appendFallback 保证多原因不互相覆盖。
    std::string fallbackWhy;
    auto appendFallback = [&](const std::string& s) {
        if (s.empty()) return;
        if (!fallbackWhy.empty()) fallbackWhy += "；";
        fallbackWhy += s;
    };
    // ---- 1.1.2 AirPlay 输出适配（AP-1.1 / AP-1.3 / AP-1.4）：入口定策 ----
    // 为什么必须在 DirectSDM 判定与解码之前：
    //   ① DoP/DSD 送到 AirPlay（网络共享流）会被系统混音与重封装改写标记 ⟹ 白噪；
    //   ② DirectSDM 判定只看 DSD 参数，不知道"目标是网络共享端点"；
    //   ③ 默认设备若在"枚举 → 开流"之间被系统换掉（插拔耳机 / AirPlay 握手 / 蓝牙），
    //      就会出现"探测 A、开流 B"，日志与听感全对不上。
    // 纪律：全部结论来自 CoreAudio transport 与只读 caps，**不按设备名猜**。
    std::string airplayNote;
    rta::platform::DeviceCaps targetCaps;
    bool targetIsAirPlay = false;
    {
        const bool localBackend = (pE.backend.empty() || pE.backend == "coreaudio" || pE.backend == "coreaudio-shared");
        if (localBackend) {
            if (pE.device.empty()) {
                for (const auto& d : mac_enum_devices()) {
                    if (d.hasOutput && d.isDefault) { pE.device = d.id; break; }
                }
            }
            auto probe = rta::platform::create_audio_output();
            if (probe) targetCaps = probe->caps(pE.device);
            targetIsAirPlay = targetCaps.sharedOnly || targetCaps.transport == "airplay";
        }
    }
    if (targetIsAirPlay) {
        // AP-1.3：AirPlay 只走系统共享输出 —— 不抢 Hog、不改设备物理格式。
        if (pE.backend != "coreaudio-shared") {
            airplayNote = "AirPlay 设备只支持系统共享输出，已自动由独占改为共享（非 bit-perfect）";
            appendFallback(airplayNote);
            pE.backend = "coreaudio-shared";
        }
        pE.hogExclusive = false;
        // AP-1.4：拒绝 DoP / Native DSD。注意这里**不是**"DSD 永久不能播"：
        // 用户把「DSD 封装」设为 PCM 时（pE.dsd == 0），DSD 源会被解码成 PCM 再输出，
        // 那是合法且明确的选择 —— 只要信号链如实写出"DSD 源 → PCM"。
        if (pE.dsd >= 64) {
            play_log("PLAY_REJECT airplay_dop device=" + pE.device + " dsd=" + std::to_string(pE.dsd) +
                     " file=" + file);
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.error = "AirPlay 不支持 DoP/DSD 直通：AirPlay 是经系统混音与网络重封装的共享输出，"
                       "DoP 的 0x05/0xFA 标记会被改写并可能产生严重噪声。"
                       "请把「DSD 封装」改为 PCM（DSD 会被解码为 PCM，非逐位直通），或改用 USB/内置声卡。";
            return false;
        }
        if (pE.directSdm) {
            // DirectSDM 同样是 DoP 装箱；挡掉它，避免落到 play_one_direct 里报一句
            // 误导性的"请切换到独占模式"（用户根本切不了，AirPlay 就没有独占）。
            pE.directSdm = false;
            appendFallback("AirPlay 不支持 DirectSDM 逐位直通，已按普通 DSD→PCM 路径处理");
            directNote = "DirectSDM 未启用：AirPlay 是共享网络输出，不支持 1-bit 直通";
        }
    }
    {
        // 把本次目标端点的传输/延迟事实落进播放状态（供 /api/status 带出）。
        // 放在这里而不是解析信号链 JSON：状态机与信号链必须同源，避免两套口径漂移。
        std::lock_guard<std::mutex> lk(ps.mtx);
        ps.outTransport     = targetCaps.transport.empty() ? std::string("unknown") : targetCaps.transport;
        ps.outLatencyKnown  = targetCaps.latencyKnown;
        ps.outLatencyMs     = targetCaps.latencyMs;
        ps.outLatencySource = targetCaps.latencySource;
        ps.outSharedOnly    = targetCaps.sharedOnly;
    }
    // ---- 1.1.2 P0-3：AHM 多电平与 DoP 1-bit 的语义冲突必须显式拒绝 ----
    // AHM 族在 SdmModulator 构造函数里被强制展开成 2^ahmBits 电平（默认 8 bit = 256 级），
    // 而 DoP v1.1 的容器只承载 **1 bit**。旧路径把多电平样本直接喂 dop_pack，后者按
    // `> 0.0` 一刀切成 1-bit —— 等于在没有对应噪声整形的条件下硬量化，
    // 带内噪声会明显恶化，而界面还写着"AHM 多电平"。这是"看起来支持、实际退化"。
    // 不做静默降档（项目纪律：降档/转 PCM 必须由用户显式选择），在这里明确拒绝并给出出路。
    if (pE.dsd >= 64 && rta::dsp::parse_modulator_family(pE.modFamily) == rta::dsp::ModulatorFamily::Ahm) {
        play_log("PLAY_REJECT ahm_dop_conflict family=ahm dsd=" + std::to_string(pE.dsd) + " file=" + file);
        std::lock_guard<std::mutex> lk(ps.mtx);
        ps.error = "调制器族 AHM 是多电平 SDM，而 DoP 容器只能承载 1-bit：两者不能同时使用。"
                   "请二选一 —— 把调制器族改成 DSD / Chebyshev / EC（1-bit 族）继续走 DoP，"
                   "或把「DSD 封装」改成 PCM 以保留 AHM 多电平输出。";
        return false;
    }
    if (p.directSdm) {
        const std::string ext = lowerExt(file);
        if (ext == ".dsf" || ext == ".dff") {
            try {
                const DsdInfo info = probe_dsd(file);
                std::string why;
                // ★ 必须用 pE：EQ 是否启用直接决定 DirectSDM 能不能直通（anyProc 判据）。
                //   用 p 的话，"设置里有 EQ 但本次请求没带"会被误判成"无处理" ⟹ 绕过 EQ 直通，
                //   那正是"切了预设声音不变"的另一条路径。
                if (direct_sdm_eligible(pE, info, why)) return play_one_direct(file, pE);
                directNote = "DirectSDM 未启用：" + why;
            } catch (const std::exception& e) {
                directNote = std::string("DirectSDM 判定失败（回退普通路径）：") + e.what();
            }
        } else {
            directNote = "DirectSDM 只对 DSD 源（.dsf / .dff）有效，本文件按普通路径播放";
        }
    }
    // 系统级时序调优：MMCSS Pro Audio + CPU 亲和 + 定时器 1ms
    RtTune rt = rta::audio::apply_playback_tuning();
    struct RtGuard { RtTune* t; ~RtGuard() { rta::audio::release_playback_tuning(*t); } } rtg{ &rt };
    try {
        // 共享模式不支持 DoP/DSD 输出：共享经系统混音引擎重采样，DoP 载波（0x05/0xFA
        // 标记）被重采样后即非法，接收端判非法并静音 —— 直接明确报错，不降质播放。
        // （DirectSDM 路径在 play_one_direct 里另有一个相同的门。）
        if (p.backend == "coreaudio-shared" && p.dsd >= 64) {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.error = "共享模式不支持 DoP/DSD（共享会重采样破坏 DoP 载波），请切换到独占模式。";
            return false;
        }
        LoadNote note;
        // HF-03 可观测性：read_any 之前先写 START —— 2.log 那种"END 有 error、前面没有 PLAY"
        // 的失败，靠 START 与 DECODE 的有无就能把故障段定位到解码/临时 WAV。
        ps.decodeMs.store(0);
        ps.ffmpegMs.store(0);
        ps.wavReadMs.store(0);
        ps.dspChunkUs.store(0);
        ps.dspTotalUs.store(0);
        ps.dspChunks.store(0);
        {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.rgMode = "off";
            ps.rgAppliedDb = 0.0;
            ps.rgClipLimited = false;
            ps.rgSource.clear();
            ps.rgNote.clear();
        }
        {
            std::lock_guard<std::mutex> lk(g_lastEndMx);
            if (g_lastEnd.isPosZeroNoErr) {
                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - g_lastEnd.tp).count();
                if (elapsedMs < 30000) {
                    play_log("PLAY_ABORT prev=" + g_lastEnd.file + " reason=superseded_by_new_play");
                }
                g_lastEnd.isPosZeroNoErr = false;
            }
        }
        play_log(p.cueStart >= 0.0
                     ? ("START file=" + file + " cue=" + cue_range_text(p.cueStart, p.cueEnd))
                     : ("START file=" + file));
        play_log(mem_line("pre-decode"));
        apply_stream_settings();
        const auto t_dec_0 = std::chrono::steady_clock::now();
        // 大文件不整曲预解码（2026-10-25 大 DSD 卡死）：先只读文件头，解码后 > 阈值就流式。
        // 判据是"解码后 PCM 字节数"（DSD64 的 271 MB 文件解出来是 517 MB），见 audio_loader.h。
        PlaySource src;
        double streamMb = 0.0;
        {
            std::string why;
            if (buf.raw.empty() && rta::audio::should_stream_decode(file, &streamMb, &why)) {
                auto st = std::make_unique<rta::audio::DsdPcmStream>();
                std::string serr;
                if (st->open(file, rta::audio::dsd_pcm_settings(), &serr)) {
                    src.rate = st->rate();
                    src.channels = st->channels();
                    src.bits = 32;
                    src.isFloat = false;
                    src.frames = st->totalFrames();
                    src.stream = std::move(st);
                    char b[240];
                    std::snprintf(b, sizeof(b),
                                  "流式解码（解码后 %.0f MB > 阈值 %.0f MB）：不整曲预解码，边读边解",
                                  streamMb, rta::audio::big_file_stream_settings().thresholdMb);
                    note.text = b;
                    play_log(std::string("STREAM_BEGIN ") + b + " file=" + file);
                } else {
                    play_log("STREAM_SKIP open failed: " + serr + " file=" + file);   // 宁可慢，也不能不出声
                }
            } else if (!why.empty()) {
                play_log("STREAM_NOT_USED " + why + " file=" + file);
            }
        }
        if (!src.stream) {
            if (buf.raw.empty()) {
                rta::audio::AudioLoadCancellationScope decodeCancel(&ps.stop);
                buf = read_any(file, &note);
            }
            else note.text = "预解码命中（整曲已在内存）";
        }
        const auto t_dec_1 = std::chrono::steady_clock::now();
        if (note.totalMs <= 0.0) {
            note.totalMs = std::chrono::duration<double, std::milli>(t_dec_1 - t_dec_0).count();
        }
        ps.decodeMs.store((long long)(note.totalMs + 0.5));
        ps.ffmpegMs.store((long long)(note.ffmpegMs + 0.5));
        ps.wavReadMs.store((long long)(note.wavReadMs + 0.5));
        // 流式时 buf 是空的：用只有元数据的 AudioBuffer 顶替 in 的元数据用途（raw 不参与）
        rta::audio::AudioBuffer inMeta;
        if (src.stream) {
            inMeta.rate = src.rate; inMeta.channels = src.channels;
            inMeta.bits = src.bits; inMeta.isFloat = src.isFloat;
        } else {
            src.mem = &buf;
            src.rate = buf.rate; src.channels = buf.channels; src.bits = buf.bits;
            src.isFloat = buf.isFloat; src.frames = buf.frames();
        }
        const rta::audio::AudioBuffer& in = src.stream ? inMeta : buf;
        const size_t srcFrames = src.frames;
        failureStage = rta::diag::Stage::Dsp;
        {
            rta::diag::Event e; e.evt="decode.done"; e.set_stage(rta::diag::Stage::Decode);
            e.str("path",file).str("format",rta::audio::lowerExt(file)).str("decoder",note.text)
             .num("rate",in.rate).num("channels",in.channels).num("bits",in.bits).num("frames",srcFrames)
             .numf("elapsed_ms",note.totalMs).numf("cue_start",p.cueStart).numf("cue_end",p.cueEnd).boolean("float",in.isFloat);
            rta::diag::diag_emit(e);
        }
        {
            char b[240];
            std::snprintf(b, sizeof(b), "stream=%d decodedMb=%.0f inBufMb=%.0f",
                          (int)src.streaming(),
                          src.streaming() ? streamMb : (double)buf.raw.size() * 4.0 / (1024.0 * 1024.0),
                          (double)buf.raw.size() * 4.0 / (1024.0 * 1024.0));
            play_log(mem_line("decoded", b));
        }
        if (!note.text.empty()) { std::lock_guard<std::mutex> lk(ps.mtx); ps.info = note.text; }
        if (!directNote.empty()) { std::lock_guard<std::mutex> lk(ps.mtx); ps.info += " ｜ " + directNote; }
        if (ps.stop.load()) return false;
        // 空解码结果不要再往下走到"设备不支持 0 Hz"——那是误导性的错误。
        if (in.rate == 0 || srcFrames == 0) {
            rta::diag::diag_emit("decode.empty",rta::diag::Stage::Decode,rta::diag::find_code("decode.read_failed"),
                {{"frames","0",rta::diag::KvKind::Num},{"format",rta::audio::lowerExt(file)}});
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.error = "解码结果为空（文件损坏、格式不支持，或 ffmpeg 解码失败）：" + file;
            return false;
        }
        // 解码成功即记 DECODE（含临时 WAV 之类 note；START 有、DECODE 无 ⟹ 死在解码段）
        {
            std::ostringstream ds;
            ds << "DECODE file=" << file
               << " rate=" << in.rate << " ch=" << in.channels << " bits=" << in.bits
               << " frames=" << srcFrames
               << " stream=" << (src.streaming() ? 1 : 0)
               << " decodeMs=" << (long long)(note.totalMs + 0.5);
            if (p.cueStart >= 0.0) ds << " cue=" << cue_range_text(p.cueStart, p.cueEnd);
            if (!note.text.empty()) ds << " note=\"" << note.text << "\"";
            play_log(ds.str());
        }
        // ---------------- CUE 分轨（2026-10-25）：把 [cueStart, cueEnd) 变成一个"虚拟文件" ----------------
        // 为什么卡在这里：此刻已经解出 in.rate / srcFrames，而下游一切（totalOut、seek 基准、
        // ISP 扫描范围、信号链 dur）都还没定 —— 这里是"本区间"能成为唯一真相源的最后一个位置。
        // 口径（与本文件 PlayParams::cueStart 的注释一致）：
        //   · srcBase/srcCount = 本轨在**解码结果**里的起点/长度（源采样率帧）；
        //   · 前 srcBase 帧永远不写设备（生产者从 srcBase 起读，不是"读出来再丢"）；
        //   · 到 srcBase+srcCount 就正常结束（eos），不是"整轨播到 40 分钟"。
        // 失败必须明确：给了 cue_start 却越界/读不了 ⟹ 报错（绝不静默从头播）。
        size_t srcBase = 0, srcCount = srcFrames;
        const bool cueOn = (p.cueStart >= 0.0);
        if (cueOn) {
            const double fileSec = (double)srcFrames / (double)in.rate;
            auto cueFail = [&](const std::string& why) {
                play_log("CUE_REJECT " + why + " cue=" + cue_range_text(p.cueStart, p.cueEnd) +
                         " file=" + file);
                std::lock_guard<std::mutex> lk(ps.mtx);
                ps.error = why;
                return false;
            };
            if (p.cueEnd >= 0.0 && p.cueEnd <= p.cueStart)
                return cueFail("CUE 分轨区间非法：终点 " + std::to_string(p.cueEnd) +
                               "s 不大于起点 " + std::to_string(p.cueStart) + "s（文件 " +
                               std::to_string(fileSec) + "s）：" + file);
            const long long b = (long long)std::llround(p.cueStart * (double)in.rate);
            if (b < 0 || (size_t)b >= srcFrames)
                return cueFail("CUE 分轨起点越界：起点 " + std::to_string(p.cueStart) +
                               "s ≥ 文件时长 " + std::to_string(fileSec) + "s：" + file);
            long long e = (p.cueEnd >= 0.0) ? (long long)std::llround(p.cueEnd * (double)in.rate)
                                            : (long long)srcFrames;
            if (e > (long long)srcFrames) e = (long long)srcFrames;
            if (e <= b)
                return cueFail("CUE 分轨区间越界：" + cue_range_text(p.cueStart, p.cueEnd) +
                               " 落在文件时长 " + std::to_string(fileSec) + "s 之外：" + file);
            srcBase  = (size_t)b;
            srcCount = (size_t)(e - (long long)b);
            play_log("CUE_RANGE cue=" + cue_range_text(p.cueStart, p.cueEnd) +
                     " base=" + std::to_string(srcBase) + " frames=" + std::to_string(srcCount) +
                     " inRate=" + std::to_string(in.rate) + " fileSec=" + std::to_string(fileSec) +
                     " file=" + file);
        }
        // 位深回退 / 端点回退等"不能悄悄变"的说明都汇进 note（进 ps.info 与信号链 JSON 的 note）
        auto appendNote = [&](const std::string& s) {
            if (s.empty()) return;
            if (!note.text.empty()) note.text += " ｜ ";
            note.text += s;
            std::lock_guard<std::mutex> lk(ps.mtx);
            if (!ps.info.empty()) ps.info += " ｜ ";
            ps.info += s;
        };
        // 独占 RENDERFAIL 回退共享后的重入：把回退原因带进 note/ps.info/信号链
        if (!extraNote.empty()) { appendNote(extraNote); appendFallback(extraNote); }
        // ---- HF-02：open 前先核对端点状态。找不到/禁用/拔出 → 日志写明，并回退默认端点 ----
        // 必须在设备能力检查之前做：失效端点会让 exclusive_rates 对任何位深都返回空列表，
        // 否则永远走不到"回退默认端点"这一步（交接单 §2.1 的并行嫌疑）。
        PlayParams pEff = p;
        // B-6「跟随源」：输出位深按源文件真实位深请求。解码容器位深（flac/ape 常为 32）不能当源位深，
        // 所以优先用 probe_media 的位深；不可信时退回 in.bits（只认 16/24 这类可信值）。
        {
            int trueSrcBits = 0;
            const rta::audio::MediaInfo probeMi = rta::audio::probe_media(file);
            if (probeMi.bits == 16 || probeMi.bits == 24 || probeMi.bits == 32) trueSrcBits = probeMi.bits;
            else if (in.bits == 16 || in.bits == 24) trueSrcBits = in.bits;
            pEff.bits = rta::audio::resolve_output_bits(pEff.bits, trueSrcBits);
        }
        // macOS：空设备由 CoreAudioOutput::open 解析为系统默认输出（§13.9 实测）；
        // 指定设备失效时 open 返回 DeviceNotFound 并带设备可见文案，不需要播放前预检。

        // ---- ReplayGain / Album Gain 决策与接入 ----
        rta::dsp::replaygain::Mode rgMode = rta::dsp::replaygain::Mode::Off;
        rta::dsp::replaygain::parse_mode(pEff.rgMode, &rgMode);
        rta::dsp::replaygain::Params rgParams;
        rgParams.mode = rgMode;
        rgParams.preventClipping = pEff.rgPreventClip;
        rgParams.preampDb = pEff.rgPreamp;

        rta::dsp::replaygain::Track tr;
        tr.path = file;
        rta::dsp::replaygain::read_tags(file, &tr.tags);

        std::vector<rta::dsp::replaygain::AlbumInfo> albums;
        if (rgParams.mode == rta::dsp::replaygain::Mode::Album) {
            std::vector<rta::dsp::replaygain::Track> albTracks = { tr };
            albums = rta::dsp::replaygain::compute_albums(albTracks, rgParams.referenceLufs);
        }
        const auto rgDec = rta::dsp::replaygain::decide(tr, rgParams, albums.empty() ? nullptr : &albums);

        // GPU 后端偏好要在建管线之前生效（DLL 是懒加载的）
        const std::string effGpuVendor = rta::dsp::normalize_gpu_vendor(
            p.gpuVendor.empty() ? settings_conf_value("gpuvendor") : p.gpuVendor);
        rta::dsp::set_gpu_vendor(effGpuVendor);
        rta::dsp::GpuBridge::instance().reload();
        dlog("stage gpu-ok");

        eng::PipelineConfig cfg;
        cfg.outBits = (pEff.bits > 0) ? pEff.bits : 24;   // B-6：-1 已在上面解析成源位深
        if (!p.shaper.empty()) cfg.shaper = parse_shaper(p.shaper);
        cfg.replayGainDb = (rgDec.active ? rgDec.appliedDb : 0.0);
        {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.rgMode = rta::dsp::replaygain::mode_name(rgParams.mode);
            ps.rgAppliedDb = cfg.replayGainDb;
            ps.rgClipLimited = (rgDec.active && rgDec.clipLimited);
            ps.rgSource = rgDec.source;
            ps.rgNote = rgDec.note;
        }
        // 2026-10-25（消除双重衰减与死锁）：
        // CoreAudio 后端音量由设备输出层（CoreAudioOutput::render）通过原子变量毫秒级实时应用；
        // Null 后端无硬件输出层，因此仅在 backend == "null" 时由 Pipeline 应用软件音量（[-120, +20] dB）。
        cfg.volumeEnabled = (p.backend == "null");
        cfg.volumeDb = cfg.volumeEnabled ? std::clamp(p.volume, -120.0, 20.0) : 0.0;
        cfg.loudnessEnabled = p.loudness;
        if (p.volRamp > 0.0) cfg.volumeRampMs = p.volRamp;
        // GPU 统一开关（本地播放 + UPnP 投放升频共用）：
        //   * auto（默认）/ off -> false，升频走 64-bit CPU + NEON SIMD
        //   * metal            -> true，显式启用 Apple Metal GPU 升频（32-bit 单精度，不可用时回退 CPU）
        cfg.gpuResample = rta::dsp::gpu_vendor_wants_metal_resample(effGpuVendor);

        // ---- 采样率（选择逻辑在 src/audio/rate_pick.h，纯函数、可离线单测）----
        // 只有 WASAPI 独占有"设备支持哪些采样率"可查。NAA / Null 没有本地设备，共享模式由
        // 系统混音率决定，这三者都把 "max" 当"跟随源"（想升频就直接选具体数值）。
        const bool wasapiExcl = (p.backend.empty() || p.backend == "coreaudio");
        // 非 WASAPI 独占（NAA / Null / 共享）没有"设备采样率"可查，follow 与 max 一样
        // 归一成"跟随源"；否则 pick_output_rate("follow") 会因为 systemRate==0 退回源率
        // 并打一条 SYSRATE_EMPTY，日志噪音且语义含糊。
        const std::string reqRate = ((p.rate == "max" || p.rate == "follow") && !wasapiExcl)
                                        ? std::string("src") : p.rate;
        // rate=max 的探测带重试（3 次 × 40ms）并刷新"上次成功列表"缓存 —— 上一首独占流刚
        // sink->close() 时 IsFormatSupported 会瞬时返回空，一次结果不足以下结论。
        std::vector<uint32_t> probeRates;
        bool rateStale = false;        // true = 本次探测为空，沿用了缓存里的上次结果
        if (reqRate == "max") {
            probeRates = probe_exclusive_rates(pEff.device, 24, in.channels);
            if (probeRates.empty()) {
                // 三次都空：先看缓存。⚠️ 这里刻意"退回上次结果"而不是退回源率 ——
                // 上一首刚用 96k 播完整首歌，本身就是这个端点支持 96k 的铁证；
                // 一次瞬时探测为空不能把它抹掉（铁律 3：判据要能证明它要证明的事）。
                probeRates = rate_cache_get(pEff.device, 24, in.channels);
                rateStale = !probeRates.empty();
            }
        }
        // ---- rate=follow：跟随【声卡当前配置的采样率】（用户 2026-10-22 功能1）----
        // 首次安装默认就是这一档（见 settings_defaults / loadSettings 的迁移注释）。
        // 取法：GetMixFormat（wasapi_shared.h 已有能力，这里复用它，不开流不出声）。
        // bit-perfect 说明：跟随系统 ≠ 跟随源，44.1k 源在 48k 混音的机器上必然重采样一次，
        // 所以这一档不承诺 bit-perfect；要 bit-perfect 仍选「保持源采样率」。
        // 独占模式下真正的开流率由我们决定，系统率只当"当前配置"的参考值 ——
        // 这正是用户要的"锁定声卡当前设置的采样率"。
        uint32_t sysRate = 0;
        if (reqRate == "follow") {
            // macOS：CoreAudio 无"混音格式"概念，跟随设备当前标称采样率（语义等价：
            // 用户要的"锁定声卡当前设置的采样率"，kAudioDevicePropertyNominalSampleRate）。
            std::string dn, di;
            mac_find_dev(pEff.device, dn, di);
            for (const auto& d : mac_enum_devices())
                if (d.id == di && d.nominalRate) { sysRate = d.nominalRate; break; }
            if (!sysRate) play_log("SYSRATE_EMPTY 设备标称率不可读");
        }
        // 用户是否选了「自动采样率」（max / 跟随源 / 未指定）。
        // ★ 判据必须用 p.rate（用户原始输入），不能用上面的 reqRate —— 非 WASAPI 后端时
        //   reqRate 被归一成 "src"，那是实现细节，不是用户意图。
        // 用途：能力不命中时的行为要分档 ——
        //   自动档的职责是「让声音出来」⟹ 挑一个设备能用的率继续播（否则 44.1k 源在只支持
        //     48k 族的端点上永远没声音，而这类端点很常见）；
        //   明确选择的职责是「如实告诉用户做不到」⟹ 保持硬失败，绝不悄悄改成别的率。
        //   保真播放器不能替用户改主意：错要错得看得见（用户选了 768k 就该知道设备做不了）。
        // follow 也属于「自动档」：它的职责是"让声音出来"，所以设备做不到系统率时
        // 允许按族策略挑一个能用的（U5 起同族优先；跨族只在 compatible 下允许）。
        const bool rateAuto = (p.rate == "max" || p.rate == "src" || p.rate.empty() ||
                               p.rate == "follow");
        // U5（Windows v3.3.11 移植）：PCM 采样率族策略。非法 conf 值由 parse 回落 Prefer
        //（不会悄悄开启跨族）；默认档位在本包是 compatible（见 PlayParams 的注释）。
        const rta::audio::RateFamilyPolicy ratePolicy =
            rta::audio::parse_rate_family_policy(p.rateFamilyPolicy);
        bool rateCrossFamily = false;   // 本次是否发生跨族 PCM 转换（信号链/status 带出）
        const rta::audio::RatePick pick =
            rta::audio::pick_output_rate(reqRate, in.rate, probeRates, sysRate);
        cfg.outRate = pick.rate;
        {
            const std::string devShown = pEff.device.empty() ? std::string("默认端点") : pEff.device;
            if (rateStale) {
                play_log("RATEPROBE_STALE 自动采样率沿用上次结果 " + std::to_string(pick.rate) +
                         " Hz（本次探测为空） device=" + devShown);
                appendNote("自动采样率沿用上次探测结果 " + std::to_string(pick.rate) +
                           " Hz（本次探测为空，端点可能正在重配置）");
            } else if (!pick.logTag.empty()) {
                // 探测为空且无缓存：绝不能当成"探测结果就是源率"（那正是第二首按 44100
                // 开流、在 PLAY 之前就报错退出的事故根因）。logTag 让日志能自证。
                play_log(pick.logTag + " " + pick.note + " device=" + devShown);
                appendNote(pick.note);
            } else if (!pick.note.empty()) {
                appendNote(pick.note);        // 例如采样率参数无法解析
            }
        }
        // ---- U5：pick 结果的 PCM 族校验（DSD/DoP 不进来）----
        // 为什么在 pick 之后：pick 只负责「挑哪个率」，族策略负责「这个率允不允许」。
        // DoP 的 cfg.outRate 随后会被载波率覆盖；DirectSDM 直通在此之前已经 return。
        // 有 max 探测表时按能力表择优（同族优先，跨族由策略决定）；其余路径（src/follow/
        // 明确数值/共享/null）只校验【实际的源→输出时钟】—— 这些路径没有能力表可查。
        if (!(p.dsd >= 64) && in.rate > 0 && pick.decided && pick.rate > 0) {
            rta::audio::RateFamilyDecision fam;
            if (reqRate == "max" && !probeRates.empty()) {
                fam = rta::audio::decide_pcm_rate(in.rate, pick.rate, probeRates, rateAuto, ratePolicy);
            } else {
                fam = rta::audio::validate_pcm_rate(in.rate, pick.rate, rateAuto, ratePolicy);
            }
            if (!fam.ok) {
                std::string why = std::string("采样率族策略（") +
                    rta::audio::rate_family_policy_name(ratePolicy) + "）不允许 PCM " +
                    std::to_string(in.rate) + " Hz → " + std::to_string(pick.rate) +
                    " Hz：" + fam.reason;
                play_log(std::string(fam.logTag) + " " + why + " device=" +
                         (pEff.device.empty() ? std::string("默认端点") : pEff.device));
                if (ui_lang_en())
                    why += " (sample-rate family policy blocked the cross-family PCM conversion;"
                           " switch it to compatible to allow it)";
                std::lock_guard<std::mutex> lk(ps.mtx);
                ps.error = why;
                return false;
            }
            if (fam.rate > 0 && fam.rate != pick.rate) {
                const std::string why2 = std::string("按采样率族策略（") +
                    rta::audio::rate_family_policy_name(ratePolicy) + "）由 " +
                    std::to_string(pick.rate) + " Hz 改为同族 " + std::to_string(fam.rate) +
                    " Hz（源 " + std::to_string(in.rate) + " Hz）";
                appendNote(why2);
                play_log("RATEFAMILY " + why2);
                cfg.outRate = fam.rate;
            }
            rateCrossFamily = fam.crossFamily;
            if (rateCrossFamily) {
                // 跨族不改率也必须让用户看见（非 bit-perfect 是事实，不能静默）。
                appendNote(fam.reason);
                play_log(std::string("RATE_CROSS_FAMILY ") + fam.reason +
                         " in=" + std::to_string(in.rate) + " out=" + std::to_string(fam.rate) +
                         " policy=" + rta::audio::rate_family_policy_name(ratePolicy));
            }
        }
        {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.rateFamilyPolicy = rta::audio::rate_family_policy_name(ratePolicy);
            ps.rateCrossFamily = rateCrossFamily;
        }

        // 自动抖动：按输出位深选型（16 bit 用 NS9，24 bit 用 LNS15，更高位深不整形）
        if (p.shaper == "auto") {
            const int ob = cfg.outBits ? cfg.outBits : in.bits;
            cfg.shaper = (ob <= 16) ? rta::dsp::Shaper::NS9
                       : (ob <= 24) ? rta::dsp::Shaper::LNS15
                                    : rta::dsp::Shaper::None;
        }

        // 过采样峰值（ISP）检测：逐块扫描（4 相 × 8 抽头）。
        // ★ 旧实现把整曲铺成 double 平面（2 声道 × 8 字节 × 帧数）：384 s DSD64 就是 1034 MB，
        //   而且 detect_isp 全曲扫描要 2887 ms —— 这正是"点播放后 7 秒没声音"的一半原因。
        //   改为块级扫描后：内存只占一块（256K 帧 ≈ 4 MB），数学与整曲扫描逐位相同。
        // ★ 必须用 sample() 而不是直接读 raw：float WAV 的 raw 是 float 的位模式。
        double preAtten = 0.0;
        double ispPeak = 0.0;
        double srcPeak = 0.0;
        long long ispOver = 0;
        std::string ispScan = "off";
        if (p.isp || p.dsd >= 64) {
            const auto t_isp_0 = std::chrono::steady_clock::now();
            const double winSec = rta::audio::big_file_stream_settings().ispPrescanSec;
            // 扫描范围按**本区间**（cue 分轨时不是整轨）：partial 判据也用 srcCount
            const bool partial = src.streaming() && (double)srcCount > winSec * (double)in.rate;
            const size_t limit = partial ? (size_t)(winSec * (double)in.rate) : srcCount;
            const BigIspScan sc = scan_isp_blocks(src, srcBase, limit, partial);
            ispPeak = sc.peak;
            srcPeak = sc.srcPeak;
            ispOver = sc.over;
            ispScan = partial ? "partial" : "full";
            const double ispMs = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - t_isp_0).count();
            char b[260];
            std::snprintf(b, sizeof(b), "scan=%s ms=%.0f frames=%zu/%zu peak=%.4f over=%lld srcPeak=%.4f base=%zu",
                          ispScan.c_str(), ispMs, sc.scannedFrames, srcCount, ispPeak, ispOver, srcPeak, srcBase);
            play_log(mem_line("isp", b));
            if (p.isp && sc.peak > 1.0) {
                const double peakDb = 20.0 * std::log10(sc.peak);
                preAtten = std::max(-3.0, -std::ceil(peakDb * 10.0) / 10.0 - 0.1);
            }
        }
        dlog("stage isp-ok");

        // DSD 调制器余量（2026-10-21）：1-bit 5 阶在 DSD64 上实测最大稳定输入约 0.65
        // （0.70 起环路锁死，输出变成满幅噪音）。这里按本曲真峰值给一个【恒定】预衰减，
        // 只削峰值、不动动态；安静曲目不衰减。不做这一步，任何接近 0 dBFS 的曲目
        // 只要选了 DSD 输出，播到第一个大动态就会"突然变噪音"。
        double modHeadroomDb = 0.0;
        if (p.dsd >= 64) {
            double peak = std::max(std::max(srcPeak, ispPeak), 1e-9);
            // 流式文件的峰值只扫了开头 isp_prescan_sec 秒：若后面出现更大的峰值而余量按前面算，
            // 1-bit 调制器会过载锁死（0.70 起环路锁死，见 dsd_integrator/modulator 注释）。
            // 所以流式 + DSD 输出时按满幅保守取值（代价约 -4.4 dB，换来"任何曲目都不会锁死"）。
            if (src.streaming() && peak < 1.0) {
                peak = 1.0;
                play_log("MODHEADROOM stream_partial_peak=1.0（流式峰值预扫只覆盖开头，按满幅保守取值）");
            }
            const double afterIsp = peak * std::pow(10.0, preAtten / 20.0);
            modHeadroomDb = rta::dsp::sdm_headroom_db(afterIsp);
            if (modHeadroomDb < 0.0) preAtten += modHeadroomDb;
            if (preAtten < -12.0) preAtten = -12.0;   // 极端峰值也不至于把曲目变哑
        }
        cfg.preAttenDb = preAtten;
        cfg.twoStage = p.twoStage;

        // ---- DSD Native：本平台没有原生 DSD 驱动通道，如实告知而不是假装在放 ----
        if (p.dsdNative) {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.error = "DSD Native 需要 Windows 专有驱动通道，macOS 上不可用；请用 DoP（CoreAudio 可承载）。";
            return false;
        }

        // ---- DSD（DoP）：管线先升到 DSD 速率，再调制 + 打包成 24-bit 载波 ----
        const bool dop = (p.dsd >= 64);
        uint32_t deviceRate = cfg.outRate;            // 设备真正打开的采样率
        uint32_t dsdRate = 0;
        if (dop) {
            const uint32_t base = (in.rate % 48000u == 0) ? 48000u : 44100u;
            dsdRate    = rta::dsp::dsd_rate(p.dsd, base);
            deviceRate = dsdRate / 16u;               // DoP 载波
            cfg.outRate = dsdRate;
            cfg.outBits = 24;                         // DoP 固定 24-bit 容器
            cfg.shaper  = rta::dsp::Shaper::None;     // 抖动交给调制器之后的 1-bit 量化
            // F-5 自证：先把**请求值**写出去（level/有效码率/载波/族/请求阶数）。
            // 真正的**生效阶数**由生产者在 stable_sdm_order() 之后覆盖（见下方调制器创建处）——
            // 用户填 7 阶、按位率被降成 5 阶时，/api/status 的 modOrder 必须是实际值，
            // 否则"我选了 EC-7"永远无法证伪（上游 261025-02 #5 同款口径）。
            // ★ carrierRate 单独给：DoP 的 PCM 载波率（= dsdRate/16，也就是 ps.outRate）
            //   与 DSD 有效码率是两个数，只给一个必然被误读成"PCM 降级"。
            set_out_format_state(out_mode_of_backend(p.backend).c_str(),
                                 p.dsd, dsdRate, deviceRate,
                                 p.modFamily.empty() ? std::string("dsd") : p.modFamily,
                                 p.modOrder > 0 ? p.modOrder : 5,
                                 std::string());
        }

        // ---- U12（2026-11-16）：1-bit SDM 拐点准入 —— 开流前闸门（在 spawn 生产者线程之前）----
        // 与设置保存闸门共用同一判定（见本文件「U12」段的 sdm_gate_admission）。
        // 生产者线程里的 mcfg 用**同一组输入**（p.modFamily + p.modCutoff，0 → 100 kHz）组装 NTF，
        // 所以这里判的就是生效配置；拒绝走播放失败路径（ps.error），绝不进线程。
        // 也绝不把 throw 塞进 SdmModulator 构造（dsd_rate_convert.h 被 cast/export 复用）。
        if (dop && sdm_gate_applies_to_family(p.modFamily)) {
            const rta::dsp::SdmCornerAdmission adm = sdm_gate_admission(p.modFamily, p.modCutoff);
            if (!adm.admitted) {
                play_log(std::string("PLAY_REJECT sdm_corner code=") + adm.code +
                         " family=" + (p.modFamily.empty() ? std::string("dsd") : p.modFamily) +
                         " modcut=" + std::to_string(p.modCutoff) + " file=" + file);
                std::lock_guard<std::mutex> lk(ps.mtx);
                ps.error = sdm_gate_human(adm);
                return false;
            }
        }

        // 设备能力检查（仅 WASAPI）。HF-01/02/04 接线（2026-10-22）：
        //   * rates.empty() 一律当「不支持/端点异常」，绝不静默放行（交接单 §6）；
        //   * 位深候选序列：请求位深 → 源位深(8/16/24/32) → 16 → 32，去重后依序检查，
        //     首个「独占支持列表含目标率」的位深生效（记 effectiveBits → cfg.outBits）；
        //   * 全不命中 → 用 probe_formats 拿三档列表，错误含 deviceId、请求 rate/bits、
        //     16/24/32 各自支持列表（不再只丢 UNSUPPORTED_FORMAT）；
        //   * 降位深必须在信号链 note 与 PLAY 日志明示，不能悄悄变（交接单 §3 风险注）；
        //   * deviceRate==0（解析不出设备率）防御：错误带 inRate/frames/rate/dsd（HF-04）。
        if (p.backend.empty() || p.backend == "coreaudio") {
            // deviceRate 为 0 表示"跟随源"——设备真正会打开的率是 in.rate（与下方 outRate 解析一致）。
            // DoP 时 deviceRate 已是 DoP 载波，必非 0。
            const uint32_t wantDevRate = dop ? deviceRate : (deviceRate ? deviceRate : in.rate);
            if (wantDevRate == 0) {
                std::lock_guard<std::mutex> lk(ps.mtx);
                char eb[256];
                std::snprintf(eb, sizeof(eb),
                              "输出采样率解析为 0（防御，拒绝开流）：inRate=%u frames=%zu rate=%s dsd=%d",
                              (unsigned)in.rate, srcFrames, p.rate.c_str(), p.dsd);
                ps.error = eb;
                return false;
            }
            // 错误文案带上源采样率与后端：日志要能自证（哪首源、哪个后端、请求的什么率）
            const std::string srcDesc = "（源采样率 " + std::to_string(in.rate) + " Hz，后端 " +
                                        (p.backend.empty() ? std::string("coreaudio") : p.backend) + "）";
            if (dop) {
                // DoP 路径：24-bit 容器固定，不参与位深回退（维持现状）；空列表不再当成功。
                // 载波率不可变（DoP 的 0x05/0xFA 标记依赖精确的 DSD/16），所以这里保持硬失败。
                // 探测带重试 + 缓存兜底：DoP 的载波率不可变（不换率），但"探测为空"绝不等于
                // "设备不支持" —— 一次瞬时为空不能让 DSD 播放被误判成硬失败。
                const auto rates = probe_rates_cached(pEff.device, 24, in.channels, "DoP 载波率检查");
                bool ok = false;
                for (auto r : rates) if (r == deviceRate) ok = true;
                if (!ok) {
                    rta::diag::Event evidence;evidence.evt="negotiate.failed";
                    evidence.set_code(rta::diag::find_code(rates.empty()?"negotiate.device_not_found":"negotiate.rate_unsupported"));
                    evidence.num("requested_rate",deviceRate).str("device",pEff.device);
                    if(!rates.empty())evidence.boolean("rate_supported",false);
                    rta::diag::diag_emit(evidence);
                    std::string list;
                    for (size_t i = 0; i < rates.size(); ++i) { if (i) list += " / "; list += std::to_string(rates[i]); }
                    std::lock_guard<std::mutex> lk(ps.mtx);
                    ps.error = (rates.empty()
                        ? ("设备独占支持列表为空（端点不可用或 24-bit 容器不被接受），无法确认 DoP 所需的 " +
                           std::to_string(deviceRate) + " Hz（DSD" + std::to_string(p.dsd) + "）。")
                        : ("设备不支持 DoP 所需的 " + std::to_string(deviceRate) + " Hz（DSD" +
                           std::to_string(p.dsd) + "）。设备支持：" + list)) +
                        "；端点 id=" + (pEff.device.empty() ? std::string("(默认端点)") : pEff.device) + srcDesc;
                    return false;
                }
            } else {
                const int reqBits = (pEff.bits > 0) ? pEff.bits : 24;   // B-6：跟随源已解析
                int bitsCand[4];
                int nBits = 0;
                auto pushBit = [&](int b) {
                    if (b != 8 && b != 16 && b != 24 && b != 32) return;   // 候选只认合法位深
                    for (int i = 0; i < nBits; ++i) if (bitsCand[i] == b) return;   // 去重
                    if (nBits < 4) bitsCand[nBits++] = b;
                };
                pushBit(reqBits);                                          // ① 请求位深（默认 24）
                if (in.bits == 8 || in.bits == 16 || in.bits == 24 || in.bits == 32)
                    pushBit(in.bits);                                      // ② 源位深
                pushBit(16);                                               // ③ 16
                pushBit(32);                                               // ④ 32
                int effBits = 0;
                // U5：自动档最近一次族策略拒绝原因（硬失败文案要说明是策略挡的，不是设备做不到）。
                std::string autoRateWhy;
                std::string autoRateTag;
                // 位深循环里每个候选位深的支持列表都留一份：目标率不命中时，自适应换率
                // 要在这三档位深里挑，不能只试最后一个（否则可能白丢一个本来能用的位深）
                std::vector<std::vector<uint32_t>> ratesByBits((size_t)std::max(nBits, 1));
                for (int i = 0; i < nBits && effBits == 0; ++i) {
                    // 探测带重试 + 缓存兜底：独占流刚 close 时 IsFormatSupported 会瞬时返回空列表，
                    // 空列表若被当成"该位深什么都不支持"，即使 rate=max 靠缓存拿到了率也照样硬失败
                    const auto rates = probe_rates_cached(pEff.device, bitsCand[i], in.channels, "位深能力检查");
                    if (i < (int)ratesByBits.size()) ratesByBits[(size_t)i] = rates;
                    if (rates.empty()) continue;     // 该位深独占全不支持/端点异常 → 试下一位深
                    for (auto r : rates) if (r == wantDevRate) { effBits = bitsCand[i]; break; }
                }
                if (effBits == 0 && rateAuto) {
                    // ---- 自适应换率：只用于「自动/跟随源」档 ----
                    // 为什么自动档要换：44.1k 源 + 只支持 48k/96k 族的端点是很常见的组合
                    //（本机就是这样），硬失败等于这类端点永远放不出声音。降一点总比不出声好。
                    // 为什么明确选择档【不换】：用户选了 96000 / 768000 就是要在那个率上听，
                    // 设备做不到时必须如实报错（见下方 effBits==0 的硬失败分支），
                    // 替用户悄悄改成别的率等于骗他 —— 这是保真播放器，不是"能响就行"的播放器。
                    // 判据用纯函数 pick_supported_rate（同族优先，避免 44.1k 换到 48k 族引入
                    // 非整数比重采样），并把它钉在 test_ratepick.cpp 里。
                    // 取【第一个非空】位深列表（位深优先于换率：能保 24-bit 就不降到 16-bit；
                    // 而且若该列表恰好含源率，就等于完全不用重采样 —— 最优解）
                    int      effBitsFB = 0;
                    uint32_t pickedRate = 0;
                    std::string pickedWhy;
                    for (int i = 0; i < nBits && effBitsFB == 0; ++i) {
                        const std::vector<uint32_t>& rates = (i < (int)ratesByBits.size())
                            ? ratesByBits[(size_t)i] : ratesByBits[0];
                        uint32_t outR = wantDevRate;
                        // U5（v3.3.11）：policy 版决策 —— 自动档跨族是否允许由族策略决定；
                        // 同族档位优先（即使低于目标率也不跨族；只有 compatible 允许跨族）。
                        const auto dec = rta::audio::decide_capability_failure(
                            rateAuto, wantDevRate, rates, outR, in.rate, ratePolicy);
                        if (dec.action == rta::audio::CapAction::FallbackRate && outR > 0) {
                            effBitsFB = bitsCand[i];
                            pickedRate = outR;
                            pickedWhy = dec.userMessage;
                        } else if (dec.action == rta::audio::CapAction::HardFail) {
                            // 自动档被族策略拒绝（不是「设备不支持」）：原因带进下面的硬失败文案。
                            autoRateWhy = dec.userMessage;
                            autoRateTag = dec.logTag;
                        }
                    }
                    if (effBitsFB != 0 && pickedRate != 0) {
                        // 设备真正打开的是 pickedRate：cfg.outRate 与 deviceRate 必须同时改。
                        // deviceRate 在 cfg.outRate 之后初始化、又在 !dop 时按 outRate 重算，
                        // 两边都改才能保证 sink->open / STAT / totalOut 三者一致（见报告里的核对链）。
                        // 位深与抖动选型交给下方既有逻辑（effBits 赋值后统一处理），不在这里重复。
                        cfg.outRate = pickedRate;
                        deviceRate  = pickedRate;   // 本分支只在 !dop 时进入（DoP 走上面的硬失败）
                        // 不能悄悄换率：note / ps.info / 信号链 JSON 都要写明（HF-01 同理）
                        std::string why = pickedWhy.empty()
                                          ? ("目标 " + std::to_string(wantDevRate) + " Hz 独占不支持，已用 " +
                                             std::to_string(pickedRate) + " Hz（源 " +
                                             std::to_string(in.rate) + " Hz 重采样，非 bit-perfect）")
                                          : pickedWhy;
                        appendNote(why);
                        bitNote = bitNote.empty() ? why : (bitNote + "；" + why);
                        appendFallback(why);   // F-5：换采样率也是"与请求不一致"
                        play_log("RATEFALLBACK " + why + " bits=" + std::to_string(effBitsFB) +
                                 " device=" + (pEff.device.empty() ? std::string("默认端点") : pEff.device));
                        // 走到这里说明已选定位深与采样率，跳过下面的硬失败
                        effBits = effBitsFB;
                    }
                }
                if (effBits == 0) {
                    // 全不命中：probe_formats 拿三档列表，错误带端点 id 与请求值
                    // none：列表为空时的占位词。中英文各自成句，绝不允许英文句里冒出「无」。
                    auto join = [](const std::vector<uint32_t>& v, const char* none = "无") {
                        std::string s;
                        for (size_t k = 0; k < v.size(); ++k) { if (k) s += "/"; s += std::to_string(v[k]); }
                        return s.empty() ? std::string(none) : s;
                    };
                    const std::vector<uint32_t> rl = ratesByBits.empty()
                        ? std::vector<uint32_t>() : ratesByBits[0];
                    std::ostringstream es;
                    es << "设备独占模式不支持 " << wantDevRate << " Hz（请求位深 " << reqBits
                       << "-bit，候选 16/24/32 全不命中）。";
                    // macOS：CoreAudio caps 是"整设备一份率表"（无按位深分档），用已探测的列表
                    es << "设备 id=" << (pEff.device.empty() ? std::string("(默认端点)") : pEff.device)
                       << "；CoreAudio 支持率: " << join(rl)
                       << srcDesc;
                    if (!rateAuto) {
                        // 明确选择档：绝不自动改率，但必须让用户清楚「做不到的是你选的那个率」
                        const auto dec = rta::audio::decide_capability_failure(false, wantDevRate, {});
                        es << "。" << dec.userMessage;
                        // U5：strict / 族未知时，跨族明确选择本身也不允许 —— 把策略原因带进同一句报错。
                        const auto fam = rta::audio::validate_pcm_rate(in.rate, wantDevRate, false, ratePolicy);
                        if (!fam.ok) es << "。" << fam.reason;
                    } else if (!autoRateWhy.empty()) {
                        // U5：自动档也可能是被族策略挡住的（设备支持列表里根本没有源族档位），
                        // 不能只报「设备不支持这个率」——用户需要知道是策略挡的、以及怎么放行。
                        es << "。" << autoRateWhy;
                    }
                    // ---- 英文界面：整句按语言二选一，**不做逐词替换** ----
                    // 数值全部沿用上面同一批变量（请求率 / 请求位深 / 端点 id / 设备支持率表 /
                    // 源采样率 / 后端），不为英文另算一遍 —— 两种语言对不上号比不翻译更糟。
                    // 错误码、diag 事件与协商判定与语言无关：evidence.reason 仍记中文原句。
                    const std::string msgZh = es.str();
                    std::string msgOut = msgZh;
                    if (ui_lang_en()) {
                        std::ostringstream en;
                        en << "Exclusive mode on the device cannot run " << wantDevRate
                           << " Hz (requested bit depth " << reqBits
                           << "-bit; none of the candidate depths 16/24/32 matched)."
                           << " Device id="
                           << (pEff.device.empty() ? std::string("(default endpoint)") : pEff.device)
                           << "; CoreAudio supported rates: " << join(rl, "none")
                           << " (source sample rate " << in.rate << " Hz, backend "
                           << (p.backend.empty() ? std::string("coreaudio") : p.backend) << ")";
                        if (!rateAuto) {
                            // 与 dec.userMessage 同一事实（明确选择档不自动改率），只是语言不同
                            en << ". You explicitly selected this sample rate, so RLPlayer reports the"
                                  " failure instead of switching rates on its own (change it in Settings,"
                                  " or set the sample rate to Max so a supported rate is picked for you).";
                            // U5：strict 下跨族明确选择连尝试都不允许（族策略原因必须可见）。
                            const auto fam = rta::audio::validate_pcm_rate(
                                in.rate, wantDevRate, false, ratePolicy);
                            if (!fam.ok)
                                en << " The strict sample-rate family policy blocks cross-family PCM conversion"
                                      " (source " << in.rate << " Hz, requested " << wantDevRate << " Hz).";
                        } else if (!autoRateWhy.empty()) {
                            // U5：自动档被族策略拒绝（与 es 里的中文原因同一事实）。
                            en << (autoRateTag == "RATE_FAMILY_BLOCKED"
                                ? ". The sample-rate family policy blocked a cross-family PCM conversion;"
                                  " switch the policy to Compatible to allow cross-family resampling."
                                : ". The sample-rate policy check rejected this conversion.");
                        }
                        msgOut = en.str();
                    }
                    const auto& rateList=ratesByBits.empty()?std::vector<uint32_t>{}:ratesByBits.front();
                    rta::diag::Event evidence; evidence.evt="negotiate.failed";
                    evidence.set_code(rta::diag::find_code(rateList.empty()?"negotiate.device_not_found":"negotiate.rate_unsupported"));
                    evidence.str("device",pEff.device).num("requested_rate",wantDevRate).str("device_rates",join(rateList));
                    if(!rateList.empty()) evidence.boolean("rate_supported",false);
                    evidence.str("reason",msgZh);rta::diag::diag_emit(evidence);
                    std::lock_guard<std::mutex> lk(ps.mtx);
                    ps.error = msgOut;
                    return false;
                }
                if (effBits != reqBits) {
                    // 不能悄悄降位深：note 进 ps.info 与信号链 JSON（PLAY 日志随之带出）
                    const std::string bn = "实际输出 " + std::to_string(effBits) + "-bit（设备不支持 " +
                                           std::to_string(reqBits) + "-bit 独占）";
                    appendNote(bn);
                    // 追加而不是覆盖：上面可能已经写过换采样的 RATEFALLBACK 说明，不能丢掉
                    bitNote = bitNote.empty() ? bn : (bitNote + "；" + bn);
                    appendFallback(bn);   // F-5：降位深同样是"与请求不一致"
                }
                cfg.outBits = effBits;
                if (p.shaper == "auto") {
                    // 位深变了，自动抖动选型跟着变（16→NS9，24→LNS15，更高不整形）
                    cfg.shaper = (cfg.outBits <= 16) ? rta::dsp::Shaper::NS9
                               : (cfg.outBits <= 24) ? rta::dsp::Shaper::LNS15
                                                     : rta::dsp::Shaper::None;
                }
            }
        }

        // ---- WASAPI 共享后端：格式由系统混音引擎（GetMixFormat）决定 ----
        // 不走独占能力检查；输出采样率与声道一律对齐混音格式：
        //   * 管线只做一次重采样到 mix_rate，系统引擎不再二次重采样（避免双重降质）；
        //   * 声道对齐 mix_channels（管线负责 downmix/upmix），否则共享开流直接错乱。
        uint32_t mixRate = 0;
        int      mixCh   = 0;
        if (p.backend == "coreaudio-shared") {
            std::string mixErr;
            // macOS 共享模式：CoreAudio 混音域恒为 float32、声道取设备输出流声道数（实测 2ch），
            // 率取设备当前标称率（§13.10.3：共享路径数值在 |v|<2^24 时逐位精确）。
            std::string dn, di;
            mac_find_dev(pEff.device, dn, di);
            for (const auto& d : mac_enum_devices()) {
                if (d.id == di) { mixRate = d.nominalRate; break; }
            }
            // 1.1.2 AP-1.3：不再无条件写死 2ch。按设备当前输出声道协商，
            // 但**只降不升**：单声道端点给 1；其余仍按 2（多声道下混/上混的听感未获真机验证，
            // 不能凭"设备报了 6ch"就擅自把管线改成 6ch —— 那是拿未验证行为冒充适配）。
            mixCh = 2;
            if (targetCaps.currentChannels == 1) mixCh = 1;
            if (targetCaps.currentChannels > 2) {
                appendNote("设备输出声道为 " + std::to_string(targetCaps.currentChannels) +
                           "，共享输出仍按 2ch 立体声协商（多声道下混未验证）");
            }
            if (!mixRate) {
                std::lock_guard<std::mutex> lk(ps.mtx);
                ps.error = "读取设备标称采样率失败（共享模式）；端点=" +
                           (pEff.device.empty() ? "(默认)" : pEff.device);
                return false;
            }
            const uint32_t wantRate = cfg.outRate ? cfg.outRate : (uint32_t)in.rate;
            if (wantRate != mixRate) {
                const std::string shareWhy = "共享模式按系统混音率 " + std::to_string(mixRate) +
                                             " Hz 输出（请求 " + std::to_string(wantRate) +
                                             " Hz，非 bit-perfect）";
                appendNote(shareWhy);
                appendFallback(shareWhy);   // F-5：共享模式改采样率是**必然**的降级路径
            }
            cfg.outRate = mixRate;                     // 下方 outRate/deviceRate 随之取 mixRate
            if (p.outChannels > 0 && p.outChannels != mixCh)
                appendNote("共享模式输出声道按系统混音 " + std::to_string(mixCh) + " ch（请求 " +
                           std::to_string(p.outChannels) + " ch 已忽略）");
            pEff.outChannels = mixCh;                  // 下方 outCh 取 pEff —— 管线负责声道变换
        }

        // 滤波器：1x 与 Nx 可独立选择。
        // 44.1/48k 与 >=88.2k 输入分别配置，避免不必要的处理。
        // DSD 输出时优先用 SDM 页那一组滤波器（与 PCM 独立）；没选就沿用 PCM 的
        std::string fname;
        if (p.dsd >= 64) {
            fname = (in.rate >= 88200)
                ? (!p.sdmFilterNx.empty() ? p.sdmFilterNx : (!p.filterNx.empty() ? p.filterNx : p.sdmFilter))
                : (!p.sdmFilter.empty() ? p.sdmFilter : p.filter);
        } else {
            fname = (in.rate >= 88200 && !p.filterNx.empty()) ? p.filterNx : p.filter;
        }
        if (!fname.empty()) {
            const auto* fp = rta::dsp::find_preset(fname, in.rate >= 88200);
            if (fp) {
                // 通过 apply_preset() 统一解析阻带衰减天花板与 apod_quality_taps 等，
                // 避免手工拷贝导致 apod-20k 等预设退化成 120 dB / 短抽头。
                rta::dsp::ResamplerConfig rcfg;
                rta::dsp::apply_preset(rcfg, *fp);
                cfg.taps = rcfg.totalTaps;
                cfg.transition = rcfg.transition;
                cfg.attenDb = rcfg.attenDb;
                cfg.filterWindow = rcfg.window;
                cfg.filterPhase = rcfg.phase;
                cfg.twoStage = rcfg.twoStage;
                cfg.apodizing = rcfg.apodizing;
                cfg.apodF1 = rcfg.apodF1;
                cfg.apodF2 = rcfg.apodF2;
                cfg.minTapsPerInput = rcfg.minTapsPerInput;
                if (rcfg.twoStage && rcfg.stage2Taps > 0) cfg.stage2Taps = rcfg.stage2Taps;
            }
        }

        // ---- 手动覆盖（设置页里可以逐项调，不再受预设限制）----
        if (p.taps > 0)       cfg.taps = std::max(1024, p.taps);
        if (p.minTapsPerInput > 0) cfg.minTapsPerInput = p.minTapsPerInput;
        if (p.atten > 0.0)    cfg.attenDb = std::min(300.0, std::max(60.0, p.atten));
        if (p.transition > 0.0) cfg.transition = std::min(0.45, std::max(0.005, p.transition));
        if (p.phase == "minimum") cfg.filterPhase = rta::dsp::PhaseKind::Minimum;
        else if (p.phase == "linear") cfg.filterPhase = rta::dsp::PhaseKind::Linear;
        else if (p.phase == "intermediate") cfg.filterPhase = rta::dsp::PhaseKind::Intermediate;

        // ---- EQ（REW / AutoEq 文本）：在【输入采样率】上工作（EQ 位于重采样之前）----
        bool eqLoaded = false;
        if (!p.eqFile.empty()) {
            std::ifstream ef(p.eqFile);
            if (!ef) {
                ef.open(path_in_exe_dir(p.eqFile.c_str()));
            }
            if (ef) {
                std::string text((std::istreambuf_iterator<char>(ef)), std::istreambuf_iterator<char>());
                // 去掉 UTF-8 BOM
                if (text.size() > 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB) text.erase(0, 3);
                try {
                    auto spec = rta::dsp::parse_eq_text(text);
                    auto chain = rta::dsp::build_eq_filters(spec, (double)in.rate);
                    if (!chain.empty() || spec.preampDb != 0.0) {
                        const size_t maxCh = (size_t)std::max(in.channels, 2);
                        if (cfg.channel.size() < maxCh) cfg.channel.resize(maxCh);
                        for (size_t c = 0; c < maxCh; ++c) {
                            cfg.channel[c].eq = chain;
                            if (spec.preampDb != 0.0) cfg.channel[c].gainDb += spec.preampDb;
                        }
                        eqLoaded = true;
                    }
                } catch (...) { /* 解析失败就当没配 */ }
            }
        }

        // ---- 20 段参数均衡 PEQ（261024-02 #6）----
        // 在【输入采样率】、现有文件 EQ 之前处理；挂在管线上，UI 改参数时引擎内部热更新。
        // prepare() 会按本次音源采样率重建全部系数（切歌/切率），最多支持 7.1（8 声道）。
        if (g_peq) {
            g_peq->prepare((double)in.rate, 8);
            cfg.peq = g_peq;
        }

        // ---- 卷积 / 房间校正：IR 是 WAV，按输出声道数铺开 ----
        bool convLoaded = false;
        if (!p.convIr.empty()) {
            try {
                rta::audio::AudioBuffer irb = read_wav(p.convIr);
                if (!irb.raw.empty()) {
                    const size_t maxCh = (size_t)std::max(in.channels, 2);
                    cfg.channel.resize(maxCh);
                    for (size_t c = 0; c < maxCh; ++c) {
                        auto& dst = cfg.channel[c];
                        dst.ir.assign(irb.frames(), 0.0);
                        const int srcCh = (irb.channels > 1) ? (int)(c % (size_t)irb.channels) : 0;
                        for (size_t n = 0; n < irb.frames(); ++n) dst.ir[n] = irb.sample(n, srcCh);
                        dst.ir = rta::dsp::resample_ir(dst.ir, irb.rate, in.rate);
                        dst.useGpu = p.convGpu;
                    }
                    convLoaded = true;
                }
            } catch (const std::exception& e) {
                rta::diag::diag_emit("dsp.ir.failed",rta::diag::Stage::Dsp,rta::diag::find_code("dsp.ir_load_failed"),{{"reason",e.what()},{"path",p.convIr}});
            } catch (...) {
                rta::diag::diag_emit("dsp.ir.failed",rta::diag::Stage::Dsp,rta::diag::find_code("dsp.ir_load_failed"));
            }
        }

        // ---------------- 流式渲染 ----------------
        // 生产者线程：分块【解码 -> DSP】-> 有界队列；本线程：按设备事件把队列写进设备。
        // 为什么必须流式：整曲一次性处理时，705.6 kHz 下 5 分钟的输出缓冲就是 1.7 GB，
        // 既会 OOM，VirtualLock 整块更会把系统拖死。分块后内存恒定在几秒量级，
        // 起播延迟也从「整曲处理时间」降到「一块的处理时间」。
        rta::render::RenderQ RQ;

        // outRate = 管线输出（DSD 时是 DSD 速率）；deviceRate = 设备真正打开的采样率
        // （DSD 时是 DoP 载波 = DSD/16）
        const uint32_t outRate  = cfg.outRate ? cfg.outRate : in.rate;
        if (!dop) deviceRate = outRate;
        // 输出声道数：0 = 跟随源。5.1/7.1 需要设备与文件都支持。
        // 共享后端：pEff.outChannels 已被强制为系统混音声道数（见上方共享归一块）。
        const int      outCh    = (pEff.outChannels > 0) ? pEff.outChannels : in.channels;
        if (outCh != in.channels) cfg.outChannels = outCh;
        {
            // 每声道增益：左右平衡 / 多声道校正
            int need = 0;
            for (int c = 0; c < outCh && c < 8; ++c) if (p.trim[c] != 0.0) need = c + 1;
            if (need > 0) {
                if ((int)cfg.channel.size() < need) cfg.channel.resize((size_t)need);
                for (int c = 0; c < need; ++c) cfg.channel[(size_t)c].gainDb = p.trim[c];
            }
        }
        const int      outBits  = cfg.outBits ? cfg.outBits : 24;   // 跟随设置里的输出位深
        // 2026-10-24（261024-02 #8）：bit-perfect 的"位深降低"必须用**源文件真实位深**（p.srcBits，由界面从
        // 元数据带下来）。解码器容器位深（flac 恒为 32）会把 16bit 源 → 24bit 输出误判成"位深降低"。
        const int srcBitsEff = p.srcBits > 0 ? p.srcBits
                              : ((in.bits > 0 && in.bits <= 24) ? in.bits : 0);
        // ★ CUE 分轨：总长按**本区间**（srcCount）算，不是整轨 —— 否则 /api/status 的 dur 与
        //   进度条都会是"整轨"的（实测会看到 dur=10s 而实际只播 4s）。
        const size_t   totalOut = (size_t)((double)srcCount * (double)deviceRate / (double)in.rate + 0.5);
        ps.outRate = deviceRate; ps.outBits = outBits; ps.inRate = in.rate;
        // F-5：把本曲**最终的**输出格式自证写进 ps（PCM 路径）。
        // 走 DoP 的分支上面已经写过一次（含 level/码率/族）；这里补的是：
        //   * PCM 路径：dsd=0 / dsdRate=0 / carrierRate=0 / modFamily 空 / modOrder=0
        //     （**没有调制器参与**，写个非零阶数就是虚构事实）
        //   * fallbackWhy：本次所有降级原因（换采样率/降位深/共享混音率改写/独占→共享回退）
        // ★ 必须在这里统一写，而不是各分支各写一次：漏一处就会出现"降级了但 fallbackWhy 空"，
        //   那比没有这个字段更糟（用户会以为没降级）。
        {
            const std::string mode = out_mode_of_backend(p.backend);
            if (dop) {
                // DoP：只补 fallbackWhy，其余字段保持上面写好的实际值
                std::lock_guard<std::mutex> lk(ps.mtx);
                ps.outFallbackWhy = fallbackWhy;
            } else {
                set_out_format_state(mode.c_str(), 0, 0, 0, std::string(), 0, fallbackWhy);
            }
        }
        ps.total.store(totalOut);

        // ---- 2026-10-25（耳机 EQ 热重载）：起播定位 ----
        // initialSeekFrac 只由「播放中切换 EQ/IR」这条路径设置（见 /api/settings 的 eqChanged 分支）。
        // 正常播放恒为 -1 ⟹ startPos 全 0 ⟹ 与旧行为逐字节相同。
        const StartPos startPos = start_pos_for(p.initialSeekFrac, srcCount, totalOut);
        if (startPos.pos > 0 || startPos.played > 0) {
            ps.played.store(startPos.played);
            std::ostringstream ss;
            ss.setf(std::ios::fixed); ss.precision(4);
            ss << "EQ_RELOAD_SEEK frac=" << p.initialSeekFrac
               << " pos=" << startPos.pos << "/" << srcCount
               << " played=" << startPos.played << "/" << totalOut
               << " eq=" << (p.eqFile.empty() ? "(none)" : p.eqFile);
            play_log(ss.str());
        }

        // 实际端点名称/id：信号链 JSON 与 RENDERFAIL 遥测共用同一来源（HF-02 + 本轮事故归因）
        std::string dev, devId;
        if (p.backend == "null") {
            dev = "Null 输出（不出声）";
            devId = "null";
        } else if (p.backend == "naa") {
            dev = p.naaHost.empty() ? "NAA 127.0.0.1:43210" : p.naaHost;
            devId = "naa";
        } else {
            mac_find_dev(pEff.device, dev, devId);
        }

        // ---- 开流**之前**的只读探测：物理格式能否锁到源格式、设备上有没有别的客户端 ----
        // 这两项必须在 verdict 之前拿到（verdict 要在信号链 JSON 里落盘），而锁物理格式
        // 发生在 sink->open() 里（更晚）。所以这里做**只读预测**：
        //   · 可用物理格式列表 + 纯函数 pick_physical_format ⟹ 预测能否锁定
        //   · kAudioDevicePropertyDeviceIsRunningSomewhere ⟹ 别人是不是正在用这个设备
        // 开流之后再用后端实测值校对（见 sinkGuard 之后），预测错了会当场纠正并记日志，
        // 绝不让"预测"顶替"实测"。
        bool devicePhysOkBeforeOpen = false;
        bool otherClientsBeforeOpen = false;
        {
            const bool isLocalBackend = (p.backend == "coreaudio");
            const bool isSharedReq = targetIsAirPlay || (p.backend == "coreaudio-shared") ||
                                     (targetCaps.sharedOnly && !targetIsAirPlay);
            if (isLocalBackend && !isSharedReq) {
                const rta::platform::macos_probe::DeviceId devId =
                    rta::platform::macos_probe::resolve_audio_device(pEff.device);
                if (devId != 0) {
                    otherClientsBeforeOpen = rta::platform::macos_probe::device_running_somewhere(devId);
                    const auto sid = rta::platform::macos_probe::first_output_stream(devId);
                    const auto avail = rta::platform::macos_probe::available_physical_formats(sid);
                    const auto pk = rta::audio::pick_physical_format(avail, in.rate, srcBitsEff);
                    devicePhysOkBeforeOpen = pk.ok;
                }
            }
        }
        // ---- bit-perfect 结论（一次性算好，信号链与 /api/status 共用）----
        // 2026-11-09（用户反馈「共享模式必然不是 bit-perfect，程序却显示是」）：
        // 判定式收敛到 src/audio/bp_verdict.h（唯一实现）。这里只负责**如实填事实**，
        // 不再各自写一遍 if 链 —— 旧的两份复制都漏了「经系统混音」这一票否决。
        rta::audio::BpInputs bpin;
        bpin.directSdmOk = (p.directSdm && directNote.empty());
        bpin.viaAirPlay  = targetIsAirPlay;
        // 共享：后端字符串是**请求**的真相；AirPlay 恒为共享（后端强制，见 open() 里的 isAirPlay 归一）。
        // 开流之后还会用后端自证（shared_mode()）再校一次，见下方 sinkGuard 之后。
        bpin.sharedMixer = targetIsAirPlay || (p.backend == "coreaudio-shared") ||
                           (targetCaps.sharedOnly && !targetIsAirPlay);
        bpin.inRate      = in.rate;
        bpin.outRate     = outRate;
        bpin.volumeDb    = p.volume;
        bpin.shaperOn    = (cfg.shaper != rta::dsp::Shaper::None);
        bpin.preAttenDb  = cfg.preAttenDb;
        bpin.eqOn        = eqLoaded;
        bpin.convOn      = convLoaded;
        bpin.dopCarrier   = dop;
        bpin.srcBits      = srcBitsEff;
        bpin.outBits      = outBits;
        bpin.replayGainDb = cfg.replayGainDb;
        // 等响度：Loudness 在"实际听音电平 >= 上界(0 dB)"时自动旁路（loudness.h:72），
        // 所以"用户开了开关"≠"真的有提升"。这里按后端同一公式算，避免把旁路当处理。
        bpin.loudnessOn  = p.loudness &&
                           (rta::dsp::replaygain::loudness_volume_db(0.0, cfg.replayGainDb) < -1e-9);
        bpin.channelMix  = (outCh != in.channels);
        bpin.floatSource = in.isFloat;
        // ---- 物理格式与"设备被谁用"（2026-11-09：真 bit-perfect 的两条硬条件）----
        // 这两项**只有后端知道**，所以必须由后端自证，不能在这里凭 backend 字符串猜。
        // 共享模式不锁物理层 ⟹ physStateKnown=false，由 sharedMixer 那条一票否决兜住。
        bpin.physStateKnown = !bpin.sharedMixer;
        bpin.physLocked     = bpin.sharedMixer ? false : devicePhysOkBeforeOpen;
        bpin.otherClients   = otherClientsBeforeOpen;
        const rta::audio::BpVerdict bpv = rta::audio::bp_verdict(bpin);
        // 方向（降采样/升采样）必须有后端证据才敢说。旧代码靠 why 文案里"重采样"三个字
        // 反推方向 ⟹ 48000→44100 被标成「PCM-PCM 升频」（用户 2026-11-09 截图）。
        const rta::audio::RateDirection bpDir = rta::audio::rate_direction(in.rate, outRate);

        // 信号链快照：源文件 -> 解码 -> 重采样 -> 抖动 -> 音量 -> 设备
        {
            const MediaInfo mi = probe_media(file);
            // HF-02：device/deviceId 反映【实际使用的端点】（含回退默认端点后的真实身份），
            // 不再无条件下写成默认设备 —— 1.log 那种"只有友好名没有 id"的日志无法区分端点失效。
            // DSD 源抽取设置（P0-5）：信号链里如实写出来，便于核对"选的是不是真生效"
            const rta::dsp::DsdConversion dsdConv = rta::dsp::parse_conversion(p.dsdConv);
            const std::string dsdConvName = rta::dsp::conversion_name(dsdConv);
            const double dsdPassbandHz = rta::dsp::conversion_passband(dsdConv);
            // 与实际执行管线完全同源地运行 plan_resampler() 汇总（不再用 outRate >= in.rate * 8 启发式猜测，
            // 也不再用静态 cfg.taps 冒充实际总抽头）。
            rta::dsp::ResampleSignalSummary sigSum;
            sigSum.nominalTaps = cfg.taps;
            sigSum.tapsPerInput = cfg.minTapsPerInput;
            sigSum.twoStage = cfg.twoStage;
            {
                rta::dsp::ResamplerConfig rsigCfg;
                rsigCfg.inRate = (uint32_t)in.rate;
                rsigCfg.outRate = outRate;
                rsigCfg.channels = outCh;
                rsigCfg.totalTaps = cfg.taps;
                rsigCfg.attenDb = cfg.attenDb;
                rsigCfg.transition = cfg.transition;
                rsigCfg.window = cfg.filterWindow;
                rsigCfg.phase = cfg.filterPhase;
                rsigCfg.twoStage = cfg.twoStage;
                rsigCfg.stage2Taps = cfg.stage2Taps;
                rsigCfg.apodizing = cfg.apodizing;
                rsigCfg.apodF1 = cfg.apodF1;
                rsigCfg.apodF2 = cfg.apodF2;
                rsigCfg.minTapsPerInput = cfg.minTapsPerInput;
                try {
                    sigSum = rta::dsp::summarize_resampler_plan(rsigCfg);
                } catch (...) {
                    // 若超过预算，后续 Pipeline 构造也会受控抛错并记入 RQ.err，不在这里崩溃。
                }
            }
            std::ostringstream sig;
            sig << "{\"src\":\"" << jesc(file) << "\""
                << ",\"codec\":\"" << jesc(mi.codec.empty() ? "wav" : mi.codec) << "\""
                << ",\"inRate\":" << in.rate
                << ",\"inBits\":" << in.bits
                << ",\"inCh\":" << in.channels
                << ",\"dur\":" << (double)srcCount / (double)in.rate
                // CUE 分轨：本曲在整轨文件里的区间（秒；cueStart<0 = 整首）。
                // 界面据此显示"本轨 0:04/0:04"而不是"整轨 10:00"。
                << ",\"cueStart\":" << p.cueStart
                << ",\"cueEnd\":" << p.cueEnd
                << ",\"fileDur\":" << (double)srcFrames / (double)in.rate
                << ",\"note\":\"" << jesc(note.text) << "\""
            << ",\"outRate\":" << outRate
            << ",\"outBits\":" << outBits
            << ",\"outCh\":" << outCh
            << ",\"device\":\"" << jesc(dev) << "\""
            << ",\"deviceId\":\"" << jesc(devId) << "\""
            // 1.1.2 AP-1.8：诊断必须能回答"这一曲到底送到了什么传输上、延迟从哪来、
            // 是共享还是独占"。这里的值全部是**本次实际**的只读探测结果，不是用户偏好。
            << ",\"transport\":\"" << jesc(targetCaps.transport) << "\""
            // 本次实际输出是否走共享（含独占失败后的回退）：两者取或，避免回退后
            // 信号链仍声称「硬件独占」（审计 2026-11-17 实测到的失实点）。
            << ",\"sharedOnly\":" << (signal_shared_only(targetCaps.sharedOnly, p.backend) ? "true" : "false")
            << ",\"outMode\":\"" << signal_out_mode(p.backend) << "\""
            << ",\"latencyKnown\":" << (targetCaps.latencyKnown ? "true" : "false")
            << ",\"latencyMs\":" << targetCaps.latencyMs
            << ",\"latencySource\":\"" << jesc(targetCaps.latencySource) << "\""
            << ",\"deviceCurrentRate\":" << targetCaps.currentRate
            << ",\"deviceCurrentChannels\":" << targetCaps.currentChannels
            << ",\"deviceCurrentBufferFrames\":" << targetCaps.currentBufferFrames
            << ",\"bitsFallback\":\"" << jesc(bitNote) << "\""
            // 2026-11-09：方向由后端给定，前端不再从 why 文案反推（降采样曾被标成升频）。
            // unknown = 两端速率没拿全 ⟹ 前端也不许声称方向。
            << ",\"rateDir\":\"" << (bpDir == rta::audio::RateDirection::Downsample ? "down"
                                      : bpDir == rta::audio::RateDirection::Upsample ? "up"
                                      : bpDir == rta::audio::RateDirection::Same ? "same" : "unknown") << "\""
                // 2026-10-23（用户 261023-02 #1）：信号链要在显眼处给出**权威的 bit-perfect 结论**，
                // 而不是让用户自己从 resample/volume/shaper/eq 等一堆字段里推。
                // 判定口径（严格）：①不重采样（outRate == in.rate）②音量增益为 0 dB ③无抖动/整形器
                // ④无 EQ / IR 卷积 ⑤非 DoP(DSD 载波必然重采样) ⑥位深未降(实际输出 ≥ 源位深)。
                // 注意：DirectSDM 一比特直通是另一条更严格的路，单独标 bitPerfect=direct。
                << ",\"resample\":" << (outRate != in.rate ? "true" : "false")
                << ",\"twoStage\":" << (sigSum.twoStage ? "true" : "false")
                << ",\"taps\":" << sigSum.actualTotalTaps
                << ",\"nominalTaps\":" << sigSum.nominalTaps
                << ",\"tapsPerPhase\":" << sigSum.tapsPerPhase
                << ",\"tapsPerInput\":" << sigSum.tapsPerInput
                << ",\"stage1Taps\":" << sigSum.stage1TapsPerPhase
                << ",\"stage2Taps\":" << sigSum.stage2TapsPerPhase
                << ",\"actualTaps\":" << sigSum.actualTotalTaps
                << ",\"filter\":\"" << jesc(fname.empty() ? std::string("Kaiser sinc") : fname) << "\""
                << ",\"phaseCode\":\"" << (cfg.filterPhase == rta::dsp::PhaseKind::Minimum ? "minimum"
                                            : (cfg.filterPhase == rta::dsp::PhaseKind::Intermediate ? "intermediate" : "linear")) << "\""
                << ",\"gpuAvailable\":" << (rta::dsp::GpuBridge::instance().available() ? "true" : "false")
                << ",\"phase\":\"" << (cfg.filterPhase == rta::dsp::PhaseKind::Minimum ? "最小相位"
                                  : (cfg.filterPhase == rta::dsp::PhaseKind::Intermediate ? "混合相位" : "线性相位")) << "\""
                << ",\"shaper\":\"" << jesc(p.shaper == "auto" ? std::string(rta::dsp::shaper_name(cfg.shaper))
                                                          : (p.shaper.empty() ? std::string("none") : p.shaper)) << "\""
                << ",\"loudness\":" << (p.loudness ? "true" : "false")
                << ",\"volume\":" << p.volume
                << ",\"buffer\":" << p.bufferMs
                << ",\"dsdKind\":\"" << jesc(p.dsdKind.empty() ? std::string("fir") : p.dsdKind) << "\""
                << ",\"dsdConv\":\"" << jesc(dsdConvName) << "\""
                << ",\"dsdPassband\":" << dsdPassbandHz
                << ",\"dsd\":" << (dop ? p.dsd : 0)
                << ",\"dsdRate\":" << (dop ? dsdRate : 0)
                << ",\"modFamily\":\"" << jesc(p.modFamily.empty() ? std::string("dsd") : p.modFamily) << "\""
                 << ",\"modOrder\":" << (dop ? (p.modOrder > 0 ? p.modOrder : 5) : 0)
                << ",\"ispPeak\":" << ispPeak
                << ",\"ispOver\":" << ispOver
                // ispScan: full（整曲扫描）/ partial（流式文件只扫开头 isp_prescan_sec 秒）/ off
                << ",\"ispScan\":\"" << ispScan << "\""
                // stream: 本次是否走流式解码（大文件）；inBufMb = 整曲缓冲大小（流式时为 0）
                << ",\"stream\":" << (src.streaming() ? "true" : "false")
                << ",\"inBufMb\":" << ((double)buf.raw.size() * 4.0 / (1024.0 * 1024.0))
                << ",\"srcPeak\":" << srcPeak
                << ",\"modHeadroom\":" << modHeadroomDb
                << ",\"preAtten\":" << preAtten
                << ",\"atten\":" << cfg.attenDb
                << ",\"conv\":" << (convLoaded ? "true" : "false")
                << ",\"irGpu\":" << (p.convGpu ? "true" : "false")
                << ",\"gpuVendor\":\"" << jesc(p.gpuVendor) << "\""
                << ",\"gpuStatus\":\"" << jesc(rta::dsp::GpuBridge::instance().status()) << "\""
                << ",\"volRamp\":" << cfg.volumeRampMs
                << ",\"bits\":" << outBits
                << ",\"srcBits\":" << p.srcBits
                << ",\"eq\":" << (eqLoaded ? "true" : "false")
                << ",\"directSdm\":false"
                << ",\"directNote\":\"" << jesc(directNote) << "\""
                << ",\"rg\":\"" << jesc(ps.rgMode) << "\""
                << ",\"rgDb\":" << ps.rgAppliedDb
                << ",\"rgClip\":" << (ps.rgClipLimited ? "true" : "false")
                << ",\"rgSource\":\"" << jesc(ps.rgSource) << "\""
                << ",\"rgNote\":\"" << jesc(ps.rgNote) << "\""
                // ---- bit-perfect 权威结论（唯一实现：src/audio/bp_verdict.h）----
                // 2026-11-09（用户反馈「共享模式必然不是 bit-perfect，程序却显示是」）：
                // 这里原本是一份**内联复制**的判定式，下面给 ps.bpState 还有第二份复制。
                // 两份都漏了「经系统混音」一票否决 —— 后端 CoreAudioOutput::bit_perfect()
                // 一直据此报 false，但它的结论从来没被界面取用 ⟹ 共享 + 源率==混音率 + 0 dB
                // 会亮出假的绿色 BIT-PERFECT。现在统一调 bp_verdict()：判据改一处，三处同步。
                << ",\"bitPerfect\":\"" << jesc(bpv.state) << "\""
                << ",\"bitPerfectWhy\":\"" << jesc(bpv.why) << "\""
                // U5（v3.3.11）：本次 PCM 采样率族策略与跨族结论；DoP/DirectSDM 也带策略名，
                // 但 rateCrossFamily 恒 false（DSD 位流/载波率不参与 PCM 族判定）。
                << ",\"rateFamilyPolicy\":\"" << jesc(ps.rateFamilyPolicy) << "\""
                << ",\"rateCrossFamily\":" << (ps.rateCrossFamily ? "true" : "false")
                << ",\"decodeMs\":" << note.totalMs
                << ",\"ffmpegMs\":" << note.ffmpegMs
                << ",\"wavReadMs\":" << note.wavReadMs
                << ",\"scanMs\":" << Library::instance().lastScanMs()
                << "}";
            recent_add(file, mi.title.empty() ? stem_or_self(file) : mi.title,
                       mi.artist, mi.album);
            // 把结论写进 ps 供 /api/status 带出。
            // 2026-11-09：这里原本是**第二份复制**的判定式（与信号链那份并列维护）。
            // 两份都漏「经系统混音」⟹ 徽标与详情页会一起说假话，而且改一处忘一处。
            // 现在两者共用同一个 bpv（见上方 bp_verdict 调用点），不存在口径漂移。
            {
                std::lock_guard<std::mutex> lk(ps.mtx);
                ps.bpState = bpv.state; ps.bpWhy = bpv.why;
                ps.bpInputs = bpin;
                ps.bpInputsKnown = true;
            }
            dlog("stage recent-ok");
            play_log(std::string("PLAY v") + RLPLAYER_VERSION + " " + sig.str());
            dlog("stage playlog-ok");
            meta_on_play(file);   // 播放触发元数据补全(设置可关;inFlight 去重,后台线程)
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.signal = sig.str();
            ps.resampleTwoStage = sigSum.twoStage;
            ps.resampleNominalTaps = sigSum.nominalTaps;
            ps.resampleTapsPerInput = sigSum.tapsPerInput;
            ps.resampleTapsPerPhase = sigSum.tapsPerPhase;
            ps.resampleStage1Taps = sigSum.stage1TapsPerPhase;
            ps.resampleStage2Taps = sigSum.stage2TapsPerPhase;
            ps.resampleActualTaps = sigSum.actualTotalTaps;
            // 2026-10-24（用户 261024-04 #8）：GPU 标志**每曲复位**。
            // 旧代码只有 DirectSDM 分支复位过 ps.gpu，普通路径一路沿用上一曲的值 ——
            // 这就是"bit-perfect 直通时右下角 GPU 图标还亮着"的直接根因。
            // 必须先复位再起生产者/渲染线程，否则它们会把上一曲的 true 当成本次的事实。
            ps.gpu = false;
            ps.gpuConvUsed.store(false);
        }
        ps.startDb.store(0.0);
        dlog("stage sig-ok");
        // ★ 必须无条件重置：旧代码只在 p.volume != 0 时写 volDb，导致上一曲
        //   拖过音量后，下一曲的实时增益 = 旧 volDb - 新 startDb（凭空多减几十 dB）。
        ps.volDb.store(p.volume);

        std::thread prod([&, rid=rta::diag::current_rid()]() {
            rta::diag::ScopedRid diagRid(rid);
            const size_t kChunk = 4096;
            uint64_t myEpoch = RQ.epoch.load();
            auto pl = std::make_unique<eng::Pipeline>(cfg);
            // ---- CUE 分轨（2026-10-25）：生产者在 [srcBase, srcBase+srcCount) 里跑 ----
            // 为什么用"从 srcBase 起读"而不是"整轨读出来再丢"：两者对设备完全等价（区间之前的
            // 帧一个都不会进 RQ），但前者不为前 4 秒付解码/DSP 的代价，40 分钟的 cue 第 12 首
            // 也不会先把前 30 分钟跑一遍。
            // seek：render_loop 给的 seekFrame 是**区间内**的帧号（h.inFrames=srcCount），
            // 所以这里加回 srcBase —— 0 = 本轨开头，这是"暂停/跳转相对本节区间"的落点。
            const size_t segEnd = srcBase + srcCount;
            size_t pos = srcBase + startPos.pos, skipOut = 0, blocksDone = 0;

            // ---- DSD：每声道一个调制器（状态必须跨块保持）+ DoP 打包残样 ----
            std::vector<std::unique_ptr<rta::dsp::SdmModulator>> mods;
            rta::dsp::DopPackState dopSt;
            std::vector<std::vector<double>> carry;
            if (dop) {
                rta::dsp::SdmConfig mcfg;
                mcfg.fs = (double)dsdRate;
                mcfg.family = rta::dsp::parse_modulator_family(p.modFamily);
                mcfg.levels = 2;                 // 1-bit (DoP)
                mcfg.order = rta::dsp::stable_sdm_order(p.modOrder > 0 ? p.modOrder : 5, mcfg.fs, mcfg.levels, mcfg.family);
                // F-5 自证：**生效阶数**如实上报（261025-02 #5 口径）。
                // stable_sdm_order 会按位率/族把 7 阶降到 5 阶（1-bit 下 7 阶 Chebyshev NTF
                // 极点阻尼比过低会极限环失稳）；若这里不覆盖，/api/status 永远显示用户填的 7，
                // "我选了 EC-7 声音不对"就永远无法从数据上证伪。
                {
                    const int effOrder = (int)mcfg.order;
                    const int reqOrder = p.modOrder > 0 ? p.modOrder : 5;
                    std::string why;
                    if (effOrder != reqOrder) {
                        why = "调制器阶数由 " + std::to_string(reqOrder) + " 阶降为 " +
                              std::to_string(effOrder) + " 阶（" + std::to_string(dsdRate) +
                              " Hz 1-bit 下高阶 NTF 不稳定，自动降阶保护）";
                    }
                    set_out_format_state(out_mode_of_backend(p.backend).c_str(),
                                         p.dsd, dsdRate, deviceRate,
                                         p.modFamily.empty() ? std::string("dsd") : p.modFamily,
                                         effOrder, why);
                }
                // 2026-11-16：与保存闸门/开流闸门**同一个**换算函数（cutoff_hz_from_modcut）。
                // 1-bit 路径的负数/NaN 已在开流前被准入拒绝，走不到这里；AHM 多电平不看
                // corner 准入，所以这里再兜一次「非正值」——用策略头的 100 kHz 地板，
                // 绝不把 NaN/负数喂给 NTF 设计（并留下日志，不静默）。
                mcfg.cutoffHz = cutoff_hz_from_modcut(p.modCutoff);
                if (!(mcfg.cutoffHz > 0.0) || !std::isfinite(mcfg.cutoffHz)) {
                    play_log("SDM_CUTOFF_FLOOR modcut=" + std::to_string(p.modCutoff) +
                             " family=" + (p.modFamily.empty() ? std::string("dsd") : p.modFamily) +
                             " -> " + std::to_string((double)rta::dsp::kSdmOneBitCornerFloorHz));
                    mcfg.cutoffHz = (double)rta::dsp::kSdmOneBitCornerFloorHz;
                }
                // 默认 0.0005：1-bit 的量化步长是 2.0，旧默认 0.01 等于注入 -34 dBFS 白噪，
                // 实测把 DSD64 的带内 SNR 从 89 dB 砍到 54 dB（听感：持续嘶声）。
                mcfg.ditherLsb = (p.modDither >= 0.0) ? p.modDither : 0.0005;
                for (int c = 0; c < outCh; ++c) mods.push_back(std::make_unique<rta::dsp::SdmModulator>(mcfg));
                carry.assign((size_t)outCh, {});
            }
            try {
                for (;;) {
                    if (RQ.abort.load()) break;
                    const long long sf = RQ.seekFrame.exchange(-1);
                    if (sf >= 0) {
                        // sf 是区间内的帧号（0 = 本轨开头）⟹ 先夹到 srcCount，再加 srcBase
                        size_t rel = (size_t)sf;
                        if (rel > srcCount) rel = srcCount;
                        const size_t target  = srcBase + rel;
                        const size_t preroll = std::min<size_t>(rel, (size_t)(0.5 * (double)in.rate));
                        pos = target - preroll;
                        skipOut = (size_t)((double)preroll * (double)outRate / (double)in.rate + 0.5);
                        // 清空滤波历史（不是重建管线：重建要重新设计 26 万抽头滤波器，秒级卡顿）
                        pl->seek_reset();

                        { std::lock_guard<std::mutex> lk(RQ.mtx); RQ.q.clear(); }
                        myEpoch = RQ.epoch.load();
                        RQ.cv.notify_all();
                    }
                    if (pos >= segEnd) break;
                    const size_t n = std::min(kChunk, segEnd - pos);
                    rta::audio::AudioBuffer c;
                    // ★ 流式：向源要这一块（整曲路径下与旧代码逐字节相同）
                    const size_t gotFrames = src.read(pos, n, c);
                    pos += gotFrames;
                    if (gotFrames == 0) break;
                    const auto t_dsp_0 = std::chrono::steady_clock::now();
                    // 2026-10-24（用户 261024-04 #8）：把 PipelineStats 收下来，才能回答
                    // 「本次卷积到底走没走 GPU」—— 旧代码传 nullptr，这个事实被直接丢掉，
                    // 于是 /api/signal 的 irGpu 只能是"用户勾了开关"（设置项），不是实测。
                    eng::PipelineStats pst;
                    rta::audio::AudioBuffer o = pl->process(c, &pst);
                    if (blocksDone++ == 0) {
                        // 首块成本 = 重采样器设计（26 万抽头）+ 一块 DSP。这是"起播延迟"里
                        // 除解码/扫描之外的第三项，必须能单独量出来（2026-10-25 大文件卡死取证）。
                        char b[200];
                        std::snprintf(b, sizeof(b), "prepareMs=%.0f coeffMb=%.1f outFrames=%zu",
                                      pst.prepareMs, (double)pst.coeffBytes / (1024.0 * 1024.0), o.frames());
                        play_log(mem_line("dsp-first-block", b));
                    }
                    if (pst.usedGpuConvolution) ps.gpuConvUsed.store(true);
                    if (!RQ.gpu.load()) RQ.gpu.store(pl->gpuResampleActive());
                    if (skipOut > 0 && !o.raw.empty()) {
                        const size_t d = std::min(skipOut, o.frames());
                        o.raw.erase(o.raw.begin(), o.raw.begin() + (long long)(d * (size_t)o.channels));
                        skipOut -= d;
                    }
                    // ---- DSD：PCM(DSD 速率) -> 1-bit -> DoP 24-bit 载波 ----
                    if (dop && !o.raw.empty()) {
                        const size_t n = o.frames();
                        std::vector<std::vector<double>> sd((size_t)outCh);
                        for (int c = 0; c < outCh; ++c) {
                            auto& v = sd[(size_t)c];
                            v = carry[(size_t)c];                    // 接着上一块的残余
                            v.reserve(v.size() + n);
                            for (size_t i = 0; i < n; ++i) v.push_back(mods[(size_t)c]->process(o.sample(i, c)));
                        }
                        const size_t total = sd[0].size();
                        const size_t use = (total / 16) * 16;        // 只打包整数个 DoP 帧
                        std::vector<const double*> sp;
                        for (auto& v : sd) sp.push_back(v.data());
                        std::vector<int32_t> packed;
                        rta::dsp::dop_pack(sp.data(), outCh, use, packed, dopSt);
                        for (int c = 0; c < outCh; ++c)
                            carry[(size_t)c].assign(sd[(size_t)c].begin() + (long long)use, sd[(size_t)c].end());
                        rta::audio::AudioBuffer nb;
                        nb.rate = deviceRate; nb.channels = outCh; nb.bits = 24; nb.isFloat = false;
                        nb.raw = std::move(packed);
                        o = std::move(nb);
                    }
                    const auto t_dsp_1 = std::chrono::steady_clock::now();
                    const long long dsp_us = std::chrono::duration_cast<std::chrono::microseconds>(t_dsp_1 - t_dsp_0).count();
                    ps.dspChunkUs.store(dsp_us);
                    ps.dspTotalUs.fetch_add(dsp_us, std::memory_order_relaxed);
                    ps.dspChunks.fetch_add(1, std::memory_order_relaxed);
                    if (o.raw.empty()) continue;
                    {
                        std::unique_lock<std::mutex> lk(RQ.mtx);
                        RQ.cv.wait(lk, [&] { return RQ.q.size() < RQ.cap || RQ.abort.load(); });
                        if (RQ.abort.load()) break;
                        RQ.q.emplace_back(std::move(o), myEpoch);
                    }
                    RQ.cv.notify_all();
                }
            } catch (const std::exception& e) {
                std::lock_guard<std::mutex> lk(RQ.mtx); RQ.err = e.what(); RQ.error = true;
            } catch (...) {
                std::lock_guard<std::mutex> lk(RQ.mtx); RQ.err = "未知异常"; RQ.error = true;
            }
            { std::lock_guard<std::mutex> lk(RQ.mtx); RQ.done = true; }
            RQ.cv.notify_all();
        });

        // 必须等第一块数据就绪再开流。实测踩到的坑：WASAPI 独占事件驱动在 Start 之后
        // 迟迟拿不到数据，驱动会判定欠载、此后【停止发事件】，GetBuffer 一直失败，
        // 表现为「播放中但一直停在 0 秒」。旧版之所以没这个问题，是因为它先把整曲处理完
        // 才 open/start —— 那份缓冲本身就是"预填充"。
        {
            std::unique_lock<std::mutex> lk(RQ.mtx);
            RQ.cv.wait_for(lk, std::chrono::seconds(15),
                           [&] { return !RQ.q.empty() || RQ.done || RQ.abort.load(); });
            if (RQ.q.empty()) {
                RQ.abort.store(true); RQ.cv.notify_all(); prod.join();
                // 归因（本轮补）：首块 15 秒未产出发生在【输出设备打开之前】，
                // 与音频设备无关 —— 解码、滤波器设计（大抽头数）、CPU 过载都会导致。
                const std::string msg = RQ.err.empty()
                    ? "渲染线程未产出数据（解码/DSP 管线 15 秒无首块输出；尚未到输出设备环节，"
                      "与音频设备无关。文件过大、滤波器抽头过多或 CPU 过载都会导致）"
                    : ("渲染失败: " + RQ.err);
                play_log("NORENDER kind=producer-first-block " + msg + " file=" + file);
                std::lock_guard<std::mutex> lk2(ps.mtx);
                ps.error = msg;
                return false;
            }
        }

        // 输出后端：独占 / 共享 / NAA / Null，由 make_sink 决定（pEff：可能已回退默认端点）
        auto sink = make_sink(pEff);
        failureStage = rta::diag::Stage::Negotiate;
        {
            rta::diag::Event e; e.evt="negotiate.request";e.set_stage(rta::diag::Stage::Negotiate);
            e.str("device",pEff.device).str("backend",pEff.backend).num("requested_rate",deviceRate)
             .num("channels",outCh).num("bits",outBits).num("buffer_ms",pEff.bufferMs)
             .num("attempt",1);
            rta::diag::diag_emit(e);
        }
        auto* ca = dynamic_cast<CoreAudioSink*>(sink.get());
        if (!sink->open(sink_opts(pEff), deviceRate, outCh, outBits)) {
            const bool isHogDenied = ca && (ca->last_error_class() == rta::platform::OutputError::DeviceBusy) && ca->hog_requested();
            if (isHogDenied) {
                failureStage = rta::diag::Stage::Io;
                rta::diag::Event e; e.evt = "io.hog_denied";
                e.set_stage(rta::diag::Stage::Io);
                e.set_code(rta::diag::find_code("io.hog_denied"));
                e.str("device", pEff.device);
                e.str("reason", ca->ao_last_error());
                rta::diag::diag_emit(e);
            } else {
                rta::diag::diag_emit("negotiate.failed",rta::diag::Stage::Negotiate,rta::diag::find_code("negotiate.format_rejected"),
                    {{"reason",sink->last_error()},{"requested_rate",std::to_string(deviceRate),rta::diag::KvKind::Num}});
            }
            RQ.abort.store(true); RQ.cv.notify_all(); prod.join();
            std::lock_guard<std::mutex> lk(ps.mtx);
            if (ca) {
                ps.hogRequested.store(ca->hog_requested());
                ps.hogAcquired.store(ca->hog_acquired());
            }
            const bool langEn = ui_lang_en();
            const std::string errBody = ca ? ca->last_error_for_lang(langEn) : sink->last_error();
            std::string msg = langEn ? ("Failed to open output backend: " + errBody)
                                     : ("打开输出后端失败: " + errBody);
            // HF-01/02：open 失败把第一刀的 OpenFail（请求格式/支持列表/HRESULT/端点 id）拼进错误，
            // 不再只剩一句 UNSUPPORTED_FORMAT。
            if (!note.text.empty()) {
                msg += langEn ? ("; note=" + note.text) : ("；note=" + note.text);
            }
            ps.error = msg;
            return false;
        }
        rta::diag::diag_emit("negotiate.accepted",rta::diag::Stage::Negotiate,nullptr,
            {{"actual_rate",std::to_string(deviceRate),rta::diag::KvKind::Num},
             {"actual_bits",std::to_string(outBits),rta::diag::KvKind::Num},
             {"buffer_frames",std::to_string(sink->buffer_frames()),rta::diag::KvKind::Num}});
        ActiveSinkGuard sinkGuard(sink.get(), dop);
        if (ca) {
            ps.hogRequested.store(ca->hog_requested());
            ps.hogAcquired.store(ca->hog_acquired());

            // ---- 2026-11-09：用**后端实测值**校正开流前的预测 ----
            // 预测（devicePhysOkBeforeOpen / otherClientsBeforeOpen）来自只读探测，
            // 实测来自 CoreAudioOutput 锁完物理格式后的读回。两者不一致时以实测为准，
            // 并记一行 PVFIX 便于事后核对"预测器有没有骗人"。
            const bool physMeasured = ca->physical_format_ok();
            const bool sharedNow    = ca->shared_output_mode();
            const rta::audio::BpInputs bpin2 = [&] {
                rta::audio::BpInputs b = bpin;
                b.physStateKnown = !sharedNow;
                b.physLocked     = physMeasured;
                if (!sharedNow) {
                    std::string note = ca->physical_note();
                    static const std::string kPhysPrefix = "物理格式未锁定：";
                    if (note.rfind(kPhysPrefix, 0) == 0) note.erase(0, kPhysPrefix.size());
                    b.physWhy = note;
                }
                b.gainNotUnity   = (std::abs(ca->render_gain() - 1.0) > 1e-12);
                // 容器丢位（源 32-bit 走 float32 / 物理位深不足）也必须进判据，
                // 否则"数值接近"又会被当成逐位一致。
                if (ca->container_lossy()) b.formatFallback = true;
                return b;
            }();
            {
                std::lock_guard<std::mutex> lk(ps.mtx);
                ps.bpInputs = bpin2;
                ps.bpInputsKnown = true;
            }
            const rta::audio::BpVerdict bpv2 = rta::audio::bp_verdict(bpin2);
            if (bpv2.state != bpv.state || bpv2.why != bpv.why) {
                play_log("PVFIX verdict " + bpv.state + " -> " + bpv2.state +
                         " (physPred=" + (devicePhysOkBeforeOpen ? "1" : "0") +
                         " physMeas=" + (physMeasured ? "1" : "0") +
                         " shared=" + (sharedNow ? "1" : "0") + ")");
                {
                    std::lock_guard<std::mutex> lk(ps.mtx);
                    ps.bpState = bpv2.state;
                    ps.bpWhy = bpv2.why;
                    // 信号链里的结论也要同步改写，否则详情页与底栏会不一致
                    std::string s = ps.signal;
                    if (bpv2.state != bpv.state) {
                        const std::string from = "\"bitPerfect\":\"" + jesc(bpv.state) + "\"";
                        const std::string to   = "\"bitPerfect\":\"" + jesc(bpv2.state) + "\"";
                        if (auto at = s.find(from); at != std::string::npos) s.replace(at, from.size(), to);
                    }
                    if (bpv2.why != bpv.why) {
                        const std::string fromW = "\"bitPerfectWhy\":\"" + jesc(bpv.why) + "\"";
                        const std::string toW   = "\"bitPerfectWhy\":\"" + jesc(bpv2.why) + "\"";
                        if (auto at2 = s.find(fromW); at2 != std::string::npos) s.replace(at2, fromW.size(), toW);
                    }
                    ps.signal = s;
                }
            }
        }
        // 2026-10-23 真机 DEBUG：打开成功也要如实带出「驱动实际接受的是哪种独占格式」。
        // 之前这句只有失败时才有，成功时用户只看到"32-bit"，根本不知道内部是紧凑24还是32容器，
        // 1.3.x「能播/不能播」的原因因此全靠猜（本机是紧凑24、UltraLite 是32容器/24有效）。

        // 2026-10-25（音量语义）：基准恒为 0.0 dB，起播初始增益直接调 set_live_gain_db(p.volume)！
        // render_loop 之后每 tick 传入的 delta（volDb - startDb）恒等于用户当前请求的绝对音量 volDb。
        if (ca) {
            ca->set_base_gain_db(0.0);
            ca->set_live_gain_db(p.volume);
        }
        if (!sink->start()) {
            RQ.abort.store(true); RQ.cv.notify_all(); prod.join();
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.hogRequested.store(false);
            ps.hogAcquired.store(false);
            const bool langEn = ui_lang_en();
            const std::string errBody = ca ? ca->last_error_for_lang(langEn) : sink->last_error();
            ps.error = langEn ? ("Failed to start output: " + errBody)
                              : ("启动输出失败: " + errBody);
            return false;
        }

        // ---- C1/C2：缓冲策略落定后记录「请求 / 实际 / 配方」（方案 §5.4）----
        // 为什么不是塞进上面的 PLAY 行：PLAY 在 open 之前就写出去了（信号链要先落盘，
        // 而设备必须等首块数据就绪才打开），那时还不知道实际缓冲。这里单独一条 PLAYBUF，
        // 字段名与方案 §5.4 一致，日志检索方便。

        // ---------------- 渲染主循环（实现在 src/audio/render_loop.h，与回归测试共用）----------------
        // 2026-10-22 事故（VM 上独占流 GetCurrentPadding 恒满 → write_available 恒 0 →
        // 200 次超时静默 break → END pos=0 error=""）之后，循环内的超时 break 带 RENDERFAIL
        // 遥测（w0/wr、last_pad、缓冲帧数、GetBuffer HRESULT、设备名/id、处置建议）。
        rta::render::RenderHost rl;
        rl.stop = &ps.stop; rl.pauseReq = &ps.pauseReq; rl.paused = &ps.paused;
        rl.seekReq = &ps.seekReq; rl.played = &ps.played;
        rl.volDb = &ps.volDb; rl.startDb = &ps.startDb; rl.dbgPad = &ps.dbgPad; rl.gpuOut = &ps.gpu;
        rl.rq = &RQ;
        rl.deviceRate = deviceRate; rl.outBits = outBits; rl.outCh = outCh;
        // inFrames/totalOut 必须是**本区间**的：render_loop 的 seek 用 inFrames 算 seekFrame，
        // 用 totalOut 换算 played 比例 —— 这两个数一旦还是整轨的，跳转就会落到文件别处。
        rl.inRate = in.rate; rl.inFrames = srcCount; rl.totalOut = totalOut;
        rl.dbgW0 = &g_dbgW0; rl.dbgWr = &g_dbgWr; rl.dbgPulls = &g_dbgPulls;
        rl.dbgClip = &g_dbgClip; rl.dbgPeak = &g_dbgPeak;
        // C2 遥测导出（/api/status 用；STAT 行本身由 render_loop 直接打印）
        rl.dbgDry = &g_dbgDry; rl.dbgDryMs = &g_dbgDryMs;
        rl.dbgEv = &g_dbgEv; rl.dbgEvInt = &g_dbgEvInt; rl.dbgProd = &g_dbgProd;
        // C1 L2 起播看门狗：8 秒太慢、4 秒 RENDERFAIL 会触发「回退共享 + 从头重播」，
        // 所以 0.8 秒零写入就重开 20ms（只对 WASAPI 独占有意义，其它后端不设这个钩子）。
        // macOS 扩展诊断：RENDERFAIL 时带出 CoreAudio 设备侧实测（render_loop 是共享代码，
        // 平台细节经钩子注入 —— Windows 侧不设钩子，日志逐字节不变）
        rl.extraDiag = [&sink]() -> std::string {
            if (auto* ca = dynamic_cast<CoreAudioSink*>(sink.get())) {
                return "coreaudio_rendered=" + std::to_string(ca->frames_rendered()) +
                       " underruns=" + std::to_string(ca->underruns()) +
                       " bp=" + (ca->bit_perfect() ? "1" : "0") +
                       " render_callbacks=" + std::to_string(ca->render_callbacks()) +
                       " max_slice=" + std::to_string(ca->maximum_slice_frames()) +
                       " render_status=" + std::to_string(ca->last_render_status()) +
                       " render_query=" + std::to_string(ca->last_render_query()) +
                       " io_restarts=" + std::to_string(ca->io_restarts()) +
                       " device_running=" + (ca->device_running() ? "1" : "0") +
                       " device_shared_with_others=" + (ca->device_shared_with_others() ? "1" : "0") +
                       // 2026-11-17：关流后设备是否仍留在独占物理格式、按几位打包，
                       // 这两个现场值决定「回退共享为何拿不到回调」的下一层判断。
                       " phys_locked=" + (ca->phys_locked() ? "1" : "0") +
                       " client_bits=" + std::to_string(ca->client_bits()) +
                       " hog_acquired=" + (ca->hog_acquired() ? "1" : "0") +
                       " cb_flags=" + std::to_string((unsigned)ca->cb_flags()) +
                       " cb_sample_time=" + std::to_string(ca->cb_sample_time()) +
                       " cb_bytes=" + std::to_string((unsigned)ca->cb_bytes()) +
                       " cb_frames=" + std::to_string((unsigned)ca->cb_frames());
            }
            return std::string();
        };
        rl.log = [](const std::string& s) { play_log(s); };
        rl.dlogFn = [](const std::string& s) { dlog(s); };
        rl.deviceLabel = dev;
        rl.deviceIdDesc = devId;
        rl.onShared = (p.backend == "coreaudio-shared");
        // 只有「默认走 WASAPI 独占」的普通 PCM 播放才允许自动回退共享；
        // DoP/DSD 绝不回退（共享会重采样破坏 DoP 载波），NAA/Null 与共享本身无关。
        rl.fallbackEligible = (sharedFallback != nullptr) && !dop &&
                              (p.backend.empty() || p.backend == "coreaudio");
        rl.dop = dop;
        // 1.1.2 P0-3：DoP 的 EOS 尾块不能补零（高 8 位标记会变成 0x00，接收端判非法 DoP）。
        // 相位从 pend 里最后**一帧真实数据**接上，而不是每段都从 0x05 重来 ——
        // 否则块边界会出现 A,A，同样非法。
        rl.dopPadFrames = [](std::vector<int32_t>& pend, size_t outCh, size_t needFrames) {
            if (outCh == 0 || needFrames == 0) return;
            uint8_t last = rta::dsp::DOP_MARKER_A;
            if (pend.size() >= outCh) {
                const uint8_t m = (uint8_t)(((uint32_t)pend[pend.size() - outCh] >> 16) & 0xFFu);
                if (m == rta::dsp::DOP_MARKER_A || m == rta::dsp::DOP_MARKER_B) last = m;
            }
            uint8_t first = (last == rta::dsp::DOP_MARKER_A) ? rta::dsp::DOP_MARKER_B
                                                            : rta::dsp::DOP_MARKER_A;
            rta::audio::append_dop_silence_frames(pend, outCh, needFrames, first);
        };
        {
            const double loopDuration = !dop && deviceRate > 0 ? double(totalOut) / deviceRate : 0;
            TrackLoopSession session(loopDuration, p.cueStart, p.cueEnd);
            if (loopDuration >= .5) rl.playbackLoop = [] {
                std::lock_guard lock(g_trackLoop.mutex);
                return g_trackLoop.range;
            };
            rta::render::render_loop(*sink, rl);
        }

        RQ.abort.store(true); RQ.cv.notify_all();
        if (prod.joinable()) prod.join();
        if (rl.renderFail) {
            // 设备持续不接受数据：完整归因原样进 ps.error —— END 不再是 error="" 悬案
            // C3（N300 掉线）：端点已消失时绝不回退共享、也不从头重播 —— 用户要 bit-perfect，
            // 静默降级比报错更有害（方案 §7）。ps.error 已在 render_loop 里写成「输出设备已断开」。
            if (sharedFallback && rl.fallbackEligible && !rl.deviceLost) *sharedFallback = true;
            {
            std::lock_guard<std::mutex> slk(g_activeSinkMtx);
            g_activeSink.store(nullptr);
            g_activeDop.store(false);
        }
            sink->close();
            { std::lock_guard<std::mutex> lk(ps.mtx); ps.error = rl.failMsg; }
            return false;
        }
        ps.paused.store(false);
        if (!ps.stop.load() && !g_shutdown.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::max(10, p.bufferMs)));      // 让设备把缓冲里的尾音放完（RENDERFAIL 路径已提前 return，不睡；停播/退出立即收尾）
        }
        {
            std::lock_guard<std::mutex> slk(g_activeSinkMtx);
            g_activeSink.store(nullptr);
            g_activeDop.store(false);
        }
        sink->close();
        if (rl.normalEnd) {
            // 显式「正常结束」语义：此后 END 的 error="" 只可能是正常播完（有 RENDER_DONE 为证）
            play_log("RENDER_DONE 正常播完 pos=" +
                     std::to_string((double)ps.played.load() / (double)deviceRate) + "s");
        } else if (ps.stop.load()) {
            play_log("RENDER_STOP 停止/切歌 pos=" +
                     std::to_string((double)ps.played.load() / (double)deviceRate) + "s");
        }
        if (!RQ.err.empty()) { std::lock_guard<std::mutex> lk(ps.mtx); ps.error = "渲染失败: " + RQ.err; }
        // error 非空 = 非正常退出（生产者异常等），绝不能当"正常播完"返回 true
        //（否则队列线程会静默续播下一曲，把故障掩盖成正常切歌）。
        return !ps.stop.load() && ps.error.empty();
    } catch (const rta::audio::DecodeFailure& e) {
        rta::diag::diag_emit("decode.failed",rta::diag::Stage::Decode,rta::diag::find_code(e.code),
            {{"format",rta::audio::lowerExt(file)},{"path",file}});
        std::lock_guard<std::mutex> lk(ps.mtx); ps.error=e.what();
    } catch (const std::exception& e) {
        if (ps.stop.load() || g_shutdown.load()) {
            return false;
        }
        rta::diag::diag_emit("play.failed",failureStage,
            failureStage==rta::diag::Stage::Decode?rta::diag::find_code("decode.read_failed"):nullptr,
            {{"reason",e.what()},{"path",file},{"format",rta::audio::lowerExt(file)}});
        std::lock_guard<std::mutex> lk(ps.mtx);
        ps.error = std::string("异常: ") + e.what();
    } catch (...) {
        std::lock_guard<std::mutex> lk(ps.mtx);
        ps.error = "未知异常";
    }
    return false;
}

// 冷重试准入：只在「共享也失败、用户没停、且本曲没播完」时允许**一次**额外尝试。
// 抽成纯函数是为了能离线钉住"绝不重试已完成播放"与"绝不因用户停止而重开"。
static bool should_cold_retry_shared(bool sharedOk, bool stopped, double fracAfter) {
    return !sharedOk && !stopped && fracAfter < 0.999;
}

// 冷重试该用哪个进度：只有「共享那次确实比进入前更靠后」才采用共享那次的进度，
// 否则沿用进入共享前的分数（失败发生在起播前时，played 只是被写成同一个起点）。
// 抽成纯函数是为了能被离线判据钉住（回归评审 2026-11-17 指出旧实现会让进度回跳）。
static double cold_retry_frac(bool advanced, size_t playedNow, size_t totalNow, double fracBefore) {
    if (!advanced || totalNow == 0) return fracBefore;
    return (double)playedNow / (double)totalNow;
}


// ---------------- 播放入口（独占 RENDERFAIL 自动回退共享）----------------
// 2026-10-22 VM 事故的落地修复：独占流开得出来但设备 4 秒不接受数据时，
// 以 wasapi-shared 重开整条 play_one（设备率取系统混音率、shaper=None、note 明示
// 已回退非 bit-perfect）；共享也失败才最终报错。DoP/DSD 不回退（impl 已把关）。
static bool play_one(const std::string& file, const PlayParams& p, rta::audio::AudioBuffer& buf) {
    auto& ps = g_ps;
    bool sharedFallback = false;
    const bool ok = play_one_impl(file, p, buf, &sharedFallback, std::string());
    if (ok || !sharedFallback) return ok;
    if (ps.stop.load()) return false;   // 用户已停止：不要再重开一遍

    // STARVING/回退不得"静默从头播"（ROADMAP 1.1.1 遗留项，2026-10-29）：
    // 修前这里无条件 `ps.played.store(0)` 再重开 —— 用户听到的是"歌突然回到开头"，
    // 日志里只有 FALLBACK_SHARED，没有任何"位置去哪了"的证据。
    // 现在用现有能力（PlayParams::initialSeekFrac + start_pos_for，EQ 热重载同一套）续播：
    //   frac = 已输出帧 / 本曲总输出帧（CUE 区间已按区间计）。两者同源，进度条不跳。
    size_t playedFrames = ps.played.load();
    size_t totalFrames  = ps.total.load();
    double frac = (totalFrames > 0) ? (double)playedFrames / (double)totalFrames : 0.0;
    double posSec = (ps.outRate > 0) ? (double)playedFrames / (double)ps.outRate : 0.0;
    // ≥99.9% 视为"已播完"：此时续播没有意义，也不该伪装成从头播一次。
    if (frac >= 0.999) {
        play_log("FALLBACK_SKIP 独占流无响应但已播到尾部 frac=" + std::to_string(frac) +
                 "，不再重开 file=" + file);
        return false;
    }

    // 2026-11-17（回归评审）：回退重开会执行 ps.volDb.store(p.volume)，把用户在播放中
    // 调过的音量重置回起播时的旧值。回退链每一级都带上**当前实时音量**，不让降级改音量。
    const double liveVolDb = ps.volDb.load();

    // 中间级（仅 PCM、仅一次）：同后端关掉 Hog 再试。
    // 依据：Hog 在 macOS 上是弱语义（本仓库实测其它进程仍可 IO），而这把 USB 设备在 Hog
    // 下只跑一个回调就停止拉数据；物理格式锁定仍保留，逐位条件不因关 Hog 而放宽。
    if (p.dsd <= 0) {
        PlayParams pH = p;
        pH.hogExclusive = false;
        pH.volume = liveVolDb;
        if (frac > 0.0) pH.initialSeekFrac = frac;
        { std::lock_guard<std::mutex> lk(ps.mtx); ps.error.clear(); }
        // 设备刚被独占流停下：USB/驱动侧需要沉降时间，否则重开常常只拿到首包就再停。
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        play_log("FALLBACK_NOHOG 独占流停止消费，关闭 Hog 后同位置重试一次（保留物理格式锁定）");
        const bool hogOk = play_one_impl(file, pH, buf, nullptr,
            "独占（Hog）设备停止消费，已关闭 Hog 重试；物理格式仍按源锁定");
        play_log(std::string("FALLBACK_NOHOG result=") + (hogOk ? "ok" : "failed"));
        if (hogOk) return true;
        if (ps.stop.load()) return false;
        // 无 Hog 那次可能又播了一段才失败：降级到共享时按最新位置续播，别退回旧帧号。
        playedFrames = ps.played.load();
        totalFrames = ps.total.load();
        frac = (totalFrames > 0) ? (double)playedFrames / (double)totalFrames : 0.0;
        posSec = (ps.outRate > 0) ? (double)playedFrames / (double)ps.outRate : 0.0;
    }

    PlayParams p2 = p;
    p2.backend = "coreaudio-shared";
    p2.shaper = "none";                 // 共享模式不追求 bit-perfect，关掉抖动整形
    p2.volume = liveVolDb;              // 共享回退不得重置用户当前音量
    const bool resume = (frac > 0.0 && frac < 1.0 && totalFrames > 0);
    if (resume) p2.initialSeekFrac = frac;
    const std::string where = resume
        ? ("已从 " + std::to_string(posSec) + "s(frac=" + std::to_string(frac) + ")续播")
        : "位置不足(未输出帧)，从 0s 重开";
    // 共享重开前同样给设备沉降时间（与 NOHOG 一致），避免继承独占留下的停流状态。
    if (p.dsd <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(300));
    play_log("FALLBACK_SHARED 独占流无响应,回退 CoreAudio 共享(非 bit-perfect) " + where +
             " played=" + std::to_string(playedFrames) + "/" + std::to_string(totalFrames) +
             " file=" + file);
    { std::lock_guard<std::mutex> lk(ps.mtx); ps.error.clear(); }
    // played 不在这里归零：由 play_one_impl 按 start_pos_for 写成续播起点（同源）。
    // 若确实没播过任何帧，start_pos_for 会给 0，那是**如实**的 0，不是被静默清掉的 0。
    if (resume) {
        std::lock_guard<std::mutex> lk(ps.mtx);
        if (!ps.outFallbackWhy.empty()) ps.outFallbackWhy += "；";
        ps.outFallbackWhy += where;
    }
    const std::string note = "独占流无响应,已回退 CoreAudio 共享(非 bit-perfect)，" + where;
    const bool sharedOk = play_one_impl(file, p2, buf, nullptr, note);

    // 2026-11-17（回归评审）：共享那次可能已经播了一段才失败。若仍用进入共享前的旧 frac，
    // 冷重试会把进度往回跳。只在「确实比进入前更靠后」时采用新进度；失败发生在起播前时
    // played 只是被写成同一个起点，不满足 > 条件，仍用旧 frac。
    const size_t playedNow = ps.played.load();
    const size_t totalNow = ps.total.load();
    const bool advanced = totalNow > 0 && playedNow > playedFrames;
    const double fracNow = cold_retry_frac(advanced, playedNow, totalNow, frac);
    if (!should_cold_retry_shared(sharedOk, ps.stop.load(), fracNow)) return sharedOk;

    // 共享也失败：设备通常刚被上一路流抢占/停止，需要沉降时间。
    // 只做**一次**冷重试（同一位置续播），不是循环；结果如实进日志。
    // 续播分数用本次尝试**之前**已刷新的 frac（其 played/total 同源同采样率）。
    // 若在失败后再读 ps.played/ps.total，二者可能分属新旧 output rate（审计 2026-11-17 指出的风险），
    // 会把续播位置算歪。
    if (fracNow >= 0.999) return false;
    play_log("RETRY_SHARED_COLD 共享流仍未接受数据，释放设备 400ms 后重试一次 frac=" +
             std::to_string(fracNow) + (advanced ? "（按共享那段的实际进度）" : "（按重开前进度）"));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    PlayParams p3 = p2;
    p3.volume = liveVolDb;             // 冷重试同样不得重置音量
    if (fracNow > 0.0) p3.initialSeekFrac = fracNow;
    { std::lock_guard<std::mutex> lk(ps.mtx); ps.error.clear(); }
    const bool retryOk = play_one_impl(file, p3, buf, nullptr, note + "（第二次尝试）");
    play_log(std::string("RETRY_SHARED_COLD result=") + (retryOk ? "ok" : "failed"));
    return retryOk;
}

// ---------------- 播放队列 ----------------

// 队列项：路径 + 可选 CUE 分轨区间（秒）。
// 为什么队列项必须自带区间：cue 把整轨展开成 N 首，这 N 条的 **path 完全相同**，
// 只按路径排队的话「下一首 / 点队列项 / 单曲循环」都会退化成「整个文件从头播」
//（这正是本轮要修的那个 bug 在队列侧的翻版）。
struct QItem {
    std::string path;
    double      cs = -1.0;   // CUE 起点（秒）；<0 = 整首
    double      ce = -1.0;   // CUE 终点（秒）；<0 = 文件末尾
    QItem() {}
    QItem(std::string p, double a = -1.0, double b = -1.0)
        : path(std::move(p)), cs(a), ce(b) {}
    bool isCue() const { return cs >= 0.0; }
    // 同一首的判定：路径 + 区间都要相等（同一 path 的不同 cue 轨是不同曲目）
    bool same(const QItem& o) const {
        if (path != o.path) return false;
        if (isCue() != o.isCue()) return false;
        if (!isCue()) return true;
        return std::fabs(cs - o.cs) < 0.001 && std::fabs(ce - o.ce) < 0.001;
    }
};

// 库里的一条曲目 → 播放侧区间（秒）。非 cue 曲目返回 false（cs/ce 不动）。
// 唯一口径来源是 library.h 的 lib_cue_range_sec（本文件不重算，避免两套算法漂移）。
static bool lib_track_cue_sec(const rta::net::LibTrack& t, double& cs, double& ce) {
    return rta::net::lib_cue_range_sec(t, cs, ce);
}

// 2026-10-27（R-4）：播放模式收敛成**单一真相源** mode ∈ {0,1,2,3}。
//
// 为什么必须收敛：原来 `repeat`(0/1/2) 与 `shuffle`(on/off) 是**两个独立字段**，
// 它们组合出 6 种状态，但用户心智里只有 4 种（顺序 / 列表循环 / 单曲循环 / 随机）。
// 两套真相的直接后果：前端按钮只能表达 3 态、`repeat=1 + shuffle=true` 这种组合
// 到底算"列表循环"还是"随机"没有定义，播放推进逻辑里两处 if 各判各的。
//
// 现在的模型（与上游 /api/playmode 一致）：
//   0 = 顺序（播到末尾停）
//   1 = 列表循环（末尾回到第 1 首）
//   2 = 单曲循环（原地重播）
//   3 = 随机（不重复当前曲）
//
// ⚠️ 向后兼容：`/api/repeat` 与 `/api/shuffle` 仍然工作，但它们**不再有独立存储**，
//    而是 mode 的派生写入口（repeat=2 ⟹ mode=2；shuffle=on ⟹ mode=3；shuffle=off ⟹ mode=0）。
//    读的时候由 mode 反推。这样"两处真相打架"在结构上不可能发生。
struct QueueState {
    std::mutex mtx;
    std::vector<QItem> items;
    size_t index = 0;
    int    mode = 0;        // 0=顺序 1=列表循环 2=单曲循环 3=随机（唯一真相源）
    std::vector<QItem> base;   // 随机前的原始顺序（关掉随机时还原）
    std::vector<QItem> sortBase; // 排序前的原始顺序（恢复默认顺序用）
    // 紧跟 POST /api/sq/play?name=...&i=k 的下一发 /api/play（无显式 index）的预期起始槽位；
    // 任何其他队列/模式/跳曲变更立即失效，避免重复路径被从 0 搜索拉回第 0 首。
    bool   sqPending = false;
    size_t sqPendingIndex = 0;

    // ---- 派生访问器：给既有代码用，语义与旧字段一一对应 ----
    // repeat：0=关 1=列表循环 2=单曲循环。随机模式下 repeat 视为 0（随机不循环）。
    int  repeat_of() const { return (mode == 1) ? 1 : (mode == 2) ? 2 : 0; }
    bool shuffle_of() const { return mode == 3; }
};
static QueueState g_q;

// ---- 队列项的一行文本 → QItem（queue_load 与具名保存队列/整列替换共用）----
static QItem item_from_line(const std::string& rest) {
    const size_t t1 = rest.find('\t');
    if (t1 == std::string::npos) return QItem(rest);
    QItem it;
    it.path = rest.substr(0, t1);
    const size_t t2 = rest.find('\t', t1 + 1);
    it.cs = std::atof(rest.c_str() + t1 + 1);
    if (t2 != std::string::npos) it.ce = std::atof(rest.c_str() + t2 + 1);
    return it;
}

static size_t queue_reindex_locked(const QItem& cur) {
    if (!cur.path.empty()) {
        for (size_t i = 0; i < g_q.items.size(); ++i) {
            if (g_q.items[i].same(cur)) { g_q.index = i; break; }
        }
    }
    if (g_q.index >= g_q.items.size()) g_q.index = g_q.items.empty() ? 0 : g_q.items.size() - 1;
    return g_q.index;
}

static std::mt19937_64& queue_rng() {
    static thread_local std::mt19937_64 rng([] {
        // 1.1.7.1：随机播放的种子改用系统 CSPRNG（arc4random_buf）。
        // 旧实现用 random_device ^ 高精度时钟凑熵 —— 在容器/沙箱里 random_device 可能退化成
        // 确定性序列，叠加时钟后仍可能撞种子；撞种子 = 两次启动听到同一个"随机"顺序。
        std::uint64_t seed = 0;
        arc4random_buf(&seed, sizeof seed);
        return seed;
    }());
    return rng;
}

// 按原索引排列重排队列；avoid 是"刚播完/正在播的那一项的原索引"，
// 保证重洗后的第一首不是它（用户最容易被"随机完又放同一首"激怒）。
// 前置：调用方持有 g_q.mtx。
static void queue_shuffle_locked(std::size_t avoid) {
    const std::size_t n = g_q.items.size();
    if (n < 2) return;
    const auto order = rta::playback::make_shuffle_order(n, queue_rng(), avoid);
    std::vector<QItem> out;
    out.reserve(n);
    for (std::size_t k : order) out.push_back(std::move(g_q.items[k]));
    g_q.items = std::move(out);
}

static void queue_set_mode_locked(int want) {
    if (want < 0 || want > 3) want = 0;
    g_q.sqPending = false;
    g_q.sqPendingIndex = 0;
    const QItem cur = (g_q.index < g_q.items.size()) ? g_q.items[g_q.index] : QItem();
    const bool wasShuffle = g_q.shuffle_of();
    const bool wantShuffle = (want == 3);
    if (wantShuffle && !wasShuffle) {
        g_q.base = g_q.items;
        // 切进随机：整表 Fisher–Yates（与竞品同机制），且不把当前曲排到第一（避免"一开随机就跳歌"的错觉）；
        // 当前曲在重排后重新定位，播放不中断。
        queue_shuffle_locked(g_q.index);
    } else if (!wantShuffle && wasShuffle) {
        if (!g_q.base.empty()) {
            g_q.items = g_q.base;
            g_q.base.clear();
        }
    }
    g_q.mode = want;
    if (!cur.path.empty()) queue_reindex_locked(cur);
}

static bool queue_advance_locked(const QItem& finishedCur, size_t fallbackIdx, size_t& outIdx) {
    g_q.sqPending = false;
    g_q.sqPendingIndex = 0;
    if (g_q.items.empty()) return false;
    bool found = false;
    size_t curIdx = 0;
    if (g_q.index < g_q.items.size() && g_q.items[g_q.index].same(finishedCur)) {
        curIdx = g_q.index;
        found = true;
    } else {
        for (size_t i = 0; i < g_q.items.size(); ++i) {
            if (g_q.items[i].same(finishedCur)) {
                curIdx = i;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        if (g_q.mode == 2) {
            outIdx = (g_q.index < g_q.items.size()) ? g_q.index : 0;
            g_q.index = outIdx;
            return true;
        }
        if (fallbackIdx < g_q.items.size()) {
            outIdx = fallbackIdx;
            g_q.index = outIdx;
            return true;
        }
        if (g_q.mode == 1 || g_q.mode == 3) {
            outIdx = 0;
            g_q.index = 0;
            return true;
        }
        return false;
    }
    if (g_q.mode == 2) {
        outIdx = curIdx;
        g_q.index = outIdx;
        return true;
    }
    if (g_q.mode == 0) {
        if (curIdx + 1 < g_q.items.size()) {
            outIdx = curIdx + 1;
            g_q.index = outIdx;
            return true;
        }
        return false;
    }
    if (g_q.mode == 1) {
        outIdx = (curIdx + 1 < g_q.items.size()) ? (curIdx + 1) : 0;
        g_q.index = outIdx;
        return true;
    }
    if (g_q.mode == 3) {
        if (g_q.items.size() <= 1) {
            outIdx = 0;
            g_q.index = 0;
            return true;
        }
        if (curIdx + 1 < g_q.items.size()) {
            outIdx = curIdx + 1;
            if (g_q.items[outIdx].same(finishedCur)) {
                for (size_t k = outIdx + 1; k < g_q.items.size(); ++k) {
                    if (!g_q.items[k].same(finishedCur)) {
                        std::swap(g_q.items[outIdx], g_q.items[k]);
                        break;
                    }
                }
                if (g_q.items[outIdx].same(finishedCur)) {
                    for (size_t k = 0; k < curIdx; ++k) {
                        if (!g_q.items[k].same(finishedCur)) {
                            outIdx = k;
                            break;
                        }
                    }
                }
            }
            g_q.index = outIdx;
            return true;
        } else {
            // 一轮走完：整表重洗，且新顺序的第一首不是刚播完的那首。
            // （判据：tests/test_shuffle_order.cpp 的 avoid 用例；本函数只负责调用顺序）
            queue_shuffle_locked(curIdx);
            outIdx = 0;
            g_q.index = 0;
            return true;
        }
    }
    return false;
}
// ---- 队列持久化：重启后仍保留播放列表 ----
static std::string queue_file() {
    // 2026-10-25（默认目录纠正）：播放队列是运行期状态，不许写进应用包。
    return path_in_exe_dir("rlplayer-playlist.txt");
}

// ---- 运行期状态文件（配置 / 日志 / 缓存）的落盘位置 ----
//
// 2026-10-25（默认目录纠正，重要）：
//   原实现 `path_in_exe_dir(name)` 把**所有**运行期文件都写在可执行文件同目录。
//   在 Windows 便携版上这是合理设计（拷走整个目录就带走配置），但在 macOS 上：
//     * 独立 CLI（build-mac/rtaweb）跑在仓库里 —— 还行；
//     * **RLPlayer.app** 的可执行文件在 Contents/MacOS/ —— 应用包是只读签名体，
//       `codesign` 之后（尤其公证/正式签名）往里写会失败或被 Gatekeeper 拒绝；
//       即使 ad-hoc 签名下能写，配置也会随 .app 被替换/升级而丢失。
//   证据：dist-mac/RLPlayer.app/Contents/MacOS/data/opra_index.json ——
//   配置确实被写进了应用包。
//
//   正确做法（macOS 规范）：配置/日志/缓存落 ~/Library/Application Support/RLPlayer
//   （platform::config_dir_utf8() / data_dir_utf8()，path_posix.h 已实现）。
//   只有在 config_dir 不可用（极端环境）时才退回 exe 目录，保持便携语义的兜底。
//
// 命名保留 path_in_exe_dir 以减小改动面，但语义已变为「运行期状态文件目录」。
// 需要"真的在 exe 旁边"的东西（例如 ffmpeg/ffprobe 的定位）不走这个函数。
static const std::string& runtime_state_dir() {
    static const std::string dir = [] {
        // 2026-10-26（debug/20261026-02 事故后加）：允许用 RLPLAYER_STATE_DIR 重定向整个状态目录。
        // 为什么必须加：本函数决定 settings.conf / 索引 / covercache / uploads 的落点，而它**硬编码**
        // 到 ~/Library/Application Support/RLPlayer，没有任何覆盖手段。后果是**任何**起实例做端点
        // 测试的动作都会写用户的真实配置 —— 本轮做预设测试时就这样污染过用户 rlplayer-settings.conf
        // 两次（rate/filter/shaper/isp 被改），只能靠事前备份还原。
        // 有了这个变量，测试只需 RLPLAYER_STATE_DIR=/tmp/xxx 就能完全隔离，不必再备份/还原。
        // 语义与既有 RLPLAYER_LIBRARY_DIR（只改库数据）不同：本变量改的是**整个**状态目录。
        // 空值 = 不覆盖，行为与以前完全一致（用户实例不受影响）。
        if (const char* env = std::getenv("RLPLAYER_STATE_DIR")) {
            if (*env) {
                std::string s(env);
                while (!s.empty() && (s.back() == '\\' || s.back() == '/')) s.pop_back();
                if (!s.empty()) return s;
            }
        }
        const std::string cfg = rta::platform::config_dir_utf8();
        if (!cfg.empty()) return cfg;
        return rta::platform::module_dir_utf8();
    }();
    return dir;
}

// 老用户数据迁移（2026-10-25，与「落点改为 config_dir」配套；缺了它等于把用户配置丢掉）。
//
// 背景：本轮之前所有运行期文件都写在 exe 目录。现在新落点是 config_dir，
// 老用户的配置仍躺在旧位置 —— 不搬的话，升级后启动读不到 settings/library/PEQ/收藏，
// 用户看到的就是「我的设置和曲库全没了」。
//
// 迁移策略（保守，绝不覆盖、绝不删）：
//   * 只搬「新位置不存在」且「旧位置存在」的项 —— 新位置已有说明用户已在新版本写过，不动；
//   * **不删旧文件**（留作回滚；磁盘代价可接受）；
//   * 逐项搬，任一失败不影响其它（失败只跳过，不阻塞启动）；
//   * exe 目录 == config_dir 时不搬（便携兜底场景本来就是同一处）。
//
// 注意：**不要**搬 data/opra_index.json 之类只读资源 —— 那是随包分发的安装产物，
// 由 make_app_mac.sh 复制，不属于用户状态。这里只列用户状态文件。
static void migrate_legacy_state_files() {
    const std::string newDir = runtime_state_dir();
    const std::string oldDir = rta::platform::module_dir_utf8();
    if (newDir.empty() || oldDir.empty() || newDir == oldDir) return;

    // 2026-10-25（用户报「改完文件夹重启又回归」的第二个根因，实测已复现）：
    // 开发机上 exe 目录是 build-mac/ —— 那里残留的旧配置会被当成「老用户数据」搬进
    // 正式配置目录，把用户刚改的设置**覆盖回去**。日志里抓到过：
    //   MIGRATE 旧位置 → config_dir：3 项；来源为旧构建目录
    // 而且每次重新编译，build-mac 里又会产生新的旧文件 ⟹ 用户感觉「一直在被重置」。
    //
    // 判据：**只有"看起来像正式安装目录"才做迁移**。开发构建目录一律跳过：
    //   * 路径里含 /build（build、build-mac、build-*）
    //   * 路径以 /Debug 或 /Release 结尾（Xcode 产物）
    //   * 可执行文件同目录存在 CMakeCache.txt（CMake 构建树的铁证）
    // 跳过迁移不影响功能：正式 .app 的 module_dir 是 .../Contents/MacOS，不会被这些规则命中。
    {
        std::string od = oldDir;
        for (char& ch : od) ch = (char)std::tolower((unsigned char)ch);
        const bool isBuildDir =
            od.find("/build") != std::string::npos ||
            (od.size() >= 8 && od.compare(od.size() - 8, 8, "/release") == 0) ||
            (od.size() >= 6 && od.compare(od.size() - 6, 6, "/debug") == 0) ||
            std::ifstream(oldDir + "/CMakeCache.txt").good();
        if (isBuildDir) {
            // 只记一次日志，避免每次启动刷屏
            static bool warned = false;
            if (!warned) {
                warned = true;
                play_log("MIGRATE 跳过：exe 目录是开发构建目录（" + oldDir +
                         "），不搬它的配置以免覆盖用户设置");
            }
            return;
        }
    }

    // 注意：rlplayer-library.conf / rlplayer-index.tsv 在非默认实例上带 ".p<port>" 后缀
    // （Library::confLeaf）。这里用前缀扫描把带后缀的一并搬，否则多实例的老索引读不到。
    static const char* kFiles[] = {
        "rlplayer-settings.conf", "rlplayer-library.conf", "rlplayer-index.tsv",
        "rlplayer-playlist.txt", "rlplayer-favs.json", "rlplayer-recent.txt",
        "rlplayer-peq.txt", "rlplayer-peq-presets.txt", "rlplayer-sources.conf",
        "rlplayer-llm.conf", "rlplayer-playback.log", "launcher.log",
    };
    // 带实例后缀的家族：前缀匹配 + 原样搬（含 .p<port> 变体）
    static const char* kPrefixes[] = {
        "rlplayer-library.conf", "rlplayer-index.tsv",
    };
    static const char* kDirs[] = { "rlplayer-meta", "recordings", "playlists", "uploads" };

    std::error_code ec;
    int moved = 0;
    for (const char* n : kFiles) {
        const std::string from = oldDir + "/" + n;
        const std::string to   = newDir + "/" + n;
        if (!fs::exists(fs::u8path(from), ec) || ec) { ec.clear(); continue; }
        if (fs::exists(fs::u8path(to), ec) && !ec) { ec.clear(); continue; }   // 新位置已有 → 不动
        ec.clear();
        fs::copy_file(fs::u8path(from), fs::u8path(to),
                      fs::copy_options::overwrite_existing, ec);
        if (!ec) ++moved;
        ec.clear();
    }
    // 前缀家族（含 .p<port> 变体）
    for (const char* pre : kPrefixes) {
        const std::string prefix(pre);
        for (auto& e : fs::directory_iterator(fs::u8path(oldDir),
                 fs::directory_options::skip_permission_denied, ec)) {
            if (ec) { ec.clear(); break; }
            const std::string nm = pathToUtf8(e.path().filename());
            if (nm.size() < prefix.size() || nm.compare(0, prefix.size(), prefix) != 0) continue;
            const std::string to = newDir + "/" + nm;
            if (fs::exists(fs::u8path(to), ec) && !ec) { ec.clear(); continue; }
            ec.clear();
            fs::copy_file(e.path(), fs::u8path(to), fs::copy_options::overwrite_existing, ec);
            if (!ec) ++moved;
            ec.clear();
        }
    }
    for (const char* n : kDirs) {
        const std::string from = oldDir + "/" + n;
        const std::string to   = newDir + "/" + n;
        if (!fs::is_directory(fs::u8path(from), ec) || ec) { ec.clear(); continue; }
        if (fs::exists(fs::u8path(to), ec) && !ec) { ec.clear(); continue; }
        ec.clear();
        fs::copy(fs::u8path(from), fs::u8path(to),
                 fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
        if (!ec) ++moved;
        ec.clear();
    }
    if (moved > 0)
        play_log("MIGRATE 旧位置 → config_dir：" + std::to_string(moved) +
                 " 项（旧文件保留未删，可回滚）；from=" + oldDir + " to=" + newDir);
}

static std::string path_in_exe_dir(const char* name) {
    const std::string& base = runtime_state_dir();
    return (name && *name) ? (base + "/" + name) : base;
}
[[maybe_unused]] static std::string path_in_exe_dir(const std::string& name) { return path_in_exe_dir(name.c_str()); }

// ================== 专辑封面在线抓取（2026-10-26，上游 c41ce97 的 mac 重做）==================
// 需求：库内嵌封面覆盖率有限，"缺图的专辑永远空白"。按「专辑名 + 艺术家」去网易云搜专辑
// （type=10）拿 picUrl，下载后缓存到磁盘。
//
// 端点契约：
//   GET  /api/lib/cover?k=<专辑键>   **只读、零网络**（只 stat / 读磁盘）
//        ① 内嵌/同目录图（沿用 albumCover 的现有逻辑 + 多曲重试 + 负缓存）
//        ② <coverdir>/<key>.jpg（网图/人工设置的正缓存）
//        ③ <coverdir>/<key>.none（负缓存，7 天有效）
//        三者都没有 → 404 + 空 body（前端 <img onerror> 露回首字母占位）
//        ★ 1.1.4-beta9：命中后统一改发 <coverdir>/thumb/<key>.jpg（<=512px JPEG，几十 KB）；
//          缩略图缺失/过期时用完整字节现场生成并落盘，生成失败照旧发原图。
//          指纹校验保持原频率（mtime/大小/同目录换图立刻失效的既有用例不许放宽）——
//          本层只削减下发字节与 WebKit 解码成本，不改变封面失效语义。
//   GET  /api/lib/cover/progress      **只读**：{"ok":true,"running":bool,"done","total",
//                                     "hit","miss","fail","lastName"}
//   POST /api/lib/cover/prefetch      **副作用端点**（进 kNeedPost）：立刻返回
//        {"ok":true,"queued":N,"candidates":N,"running":true}，网络全部丢到后台线程
//        · 不给 k：库里所有「内嵌无封面且无缓存」的专辑
//        · 给 k（逗号/换行分隔）：只抓这几张（UI 打开专辑页时可单点预热）
//        上一轮还在跑 ⟹ {"ok":true,"queued":0,"running":false}（不排队，前端下次再试）
//   POST /api/lib/cover/set?k=<16位十六进制>  body = 图片原始字节（人工补封面）
//
// ★ 为什么绝不能在请求线程里发网络：一次网易搜索 3 s、一张专辑 6 s；放进请求线程
//   就把整站（含 /api/ping 与静态页）全部排队 —— 这正是"封面页卡死"的老病根。
//
// ★ mac 与上游的四处**故意改写**（本段是移植的核心价值，别退回 Windows 写法）：
//   ① 缓存目录：上游 `<exe>\covercache\`（便携版语义）；mac 用 runtime_state_dir()/covercache
//      —— .app 内是只读签名区，写进去在正式签名后必失败。额外支持 RLPLAYER_COVER_DIR
//      覆盖，让测试指向干净的临时目录（不受历史缓存干扰）。
//   ② 原子改名：上游先试 MoveFileExW、失败再 rename；mac 没有 MoveFileExW，
//      直接「先写 .part，再 std::filesystem::rename」（同卷 rename 本身原子）。
//   ③ 网络：上游 WinHTTP；mac 走已有的 rta::net::http_get/http_post（platform/http.h 封装）。
//   ④ 路径：上游 widen() 宽字符；mac 的 widen() 是**保序恒等**，fs::path(wstring) 对中文
//      路径直接抛 "locale not supported"（已实测）⟹ 一律 std::filesystem::u8path。
//   ⑤ 目录穿越防护（?k= 白名单）：与平台无关，照做（见 tools/cover_fetch.h 的 cover_key_slug）。
//
// 缓存布局（用户可直接删掉重来）：
//   <coverdir>/<key>.jpg        正缓存（永久，直到用户手动删）
//   <coverdir>/<key>.jpg.part   写入中（rename 前；读侧永远看不到半张图）
//   <coverdir>/<key>.none       负缓存（空文件；mtime 超过 7 天即视为过期，可再抓一次）
// 只有「服务器明确答复没有」才写 .none；断网/超时/异常（HTTP status==0）**不写** ——
//   否则一次离线运行就把 7 天负缓存全污染成"没有封面"，用户联网后再也看不到图。
//   （瞬态失败只计数 fail，下一轮 prefetch 会重试。）
//
// 兜底开关：环境变量 RLPLAYER_COVER_HOST（scheme://host）可把搜索请求指到别处
//   （自动化测试用不可达地址验证「断网不崩、不污染负缓存」）。
// RLPLAYER_COVER_DIR 覆盖缓存目录；两者都为空 = 默认行为。

// 缓存目录：只解析一次（列表端点每张专辑都会问）
static const std::string& cover_cache_dir() {
    static const std::string d = [] {
        // 测试/多实例隔离优先（与 RLPLAYER_STATE_DIR 同风格）：空值 = 不覆盖。
        if (const char* env = std::getenv("RLPLAYER_COVER_DIR")) {
            if (*env) {
                std::string s(env);
                while (!s.empty() && (s.back() == '\\' || s.back() == '/')) s.pop_back();
                if (!s.empty()) return s;
            }
        }
        // mac 口径：放运行期状态目录（~/Library/Application Support/RLPlayer/covercache），
        // 绝不放进 .app 包内 —— 那是只读签名区，正式签名/公证后写入必失败。
        return path_in_exe_dir("covercache");
    }();
    return d;
}

// 封面抓取的**纯逻辑**全部在 tools/cover_fetch.h（可离线单测：目录穿越/Dice/图片头/负缓存过期）。
// 这里只做平台接线：目录注入、HTTP、后台线程、路由。
static rta::cover::CoverPaths cover_paths(const std::string& key) {
    return rta::cover::cover_paths_in(cover_cache_dir(), key);
}
// 人工封面独立存放：在线抓取与本地抽取都不覆盖用户选择。
static std::string cover_manual_dir() { return cover_cache_dir() + "/manual"; }

/// v3.3.11 /api/meta 的 coverSource 判定：本曲是否**当前生效**手动封面。
/// 与 /api/cover 同口径：key = track:<hash>；有 .source.json（reset 标记）时手动封面不生效。
static bool cover_manual_active_for(const std::string& file) {
    if (file.empty()) return false;
    const std::string key =
        "track:" + rta::meta::MetaStore::hashOf(rta::net::lib_path_key(file));
    if (!rta::cover::cover_has_disk_in(cover_manual_dir(), key)) return false;
    const rta::cover::CoverPaths mp = rta::cover::cover_paths_in(cover_manual_dir(), key);
    std::error_code mec;
    const bool resetDeclared = fs::exists(fs::u8path(mp.jpg + ".source.json"), mec);
    return !resetDeclared;
}
static bool cover_read_manual(const std::string& key, std::vector<unsigned char>& out) {
    return rta::cover::cover_read_cached_in(cover_manual_dir(), key, out);
}
static bool cover_has_disk(const std::string& key) {
    return rta::cover::cover_has_disk_in(cover_manual_dir(), key) ||
           rta::cover::cover_has_disk_in(cover_cache_dir(), key);
}
static bool cover_read_cached(const std::string& key, std::vector<unsigned char>& out) {
    return rta::cover::cover_read_cached_in(cover_cache_dir(), key, out);
}
static bool cover_neg_fresh(const std::string& key) {
    return rta::cover::cover_neg_fresh_in(cover_cache_dir(), key);
}
static const char* cover_mime_of(const std::vector<unsigned char>& b) {
    return rta::cover::cover_mime_of(b);
}

// 2026-11-08（1.1.4-beta7 #2）：单曲封面兜底 —— 本曲没有可用的内嵌/同目录封面时，回退到所属专辑封面。
// 与 /api/lib/cover 三条来源**同序**（人工 > 专辑内嵌 > 在线抓取缓存），且全部零网络：
//   * manual/<albumKey>.jpg      用户手工设置（永久优先）
//   * Library::albumCover()      专辑内 cv=1 曲目优先；内部 12s 预算 + 并发闸门 + embedcache
//   * covercache/<albumKey>.jpg  在线抓取的正缓存
// 返回 true 时 bytes/mime 可直接回给 /api/cover；false = 确实没有可兜底的图（保持 404，不造假图）。
static bool cover_track_album_fallback(const std::string& file, std::vector<unsigned char>& bytes,
                                       std::string& mime, std::string* source) {
    auto& lib = Library::instance();
    std::string albumKey;
    if (!lib.albumKeyOfTrack(file, albumKey) || albumKey.empty()) return false;
    rta::net::LibAlbum alb;
    const bool albumHasEmbed = lib.album(albumKey, alb) && alb.hasCover;
    const bool albumManual = rta::cover::cover_has_disk_in(cover_manual_dir(), albumKey);
    const bool albumOnline = rta::cover::cover_has_disk_in(cover_cache_dir(), albumKey);
    if (rta::net::lib_cover_fallback_source(false, albumHasEmbed, albumManual, albumOnline) ==
        rta::net::LibCoverFallback::None) {
        return false;
    }
    bytes.clear();
    if (cover_read_manual(albumKey, bytes) && !bytes.empty()) {
        mime = cover_mime_of(bytes);
        if (source) *source = "album-manual";
        return true;
    }
    bytes.clear();
    if (albumHasEmbed) {
        std::string localSource;
        bool busy = false;
        if (lib.albumCover(albumKey, bytes, mime, &localSource, &busy) && !bytes.empty()) {
            if (source) *source = std::string("album-") + localSource;
            return true;
        }
        bytes.clear();
        mime = "image/png";
    }
    if (cover_read_cached(albumKey, bytes) && !bytes.empty()) {
        mime = cover_mime_of(bytes);
        if (source) *source = "album-net";
        return true;
    }
    bytes.clear();
    return false;
}

// /api/meta 专用：**便宜**地问「本曲缺封面时，专辑有没有可兜底的图」。
// 绝不在这里跑 ffmpeg（内嵌图抽取由 /api/cover 在 <img> 加载时按需做）；只读扫描期
// hasCover 标志 + 两次 stat，保证 /api/meta 的延迟不被封面拖累。
static bool cover_track_album_available(const std::string& file) {
    auto& lib = Library::instance();
    std::string albumKey;
    if (!lib.albumKeyOfTrack(file, albumKey) || albumKey.empty()) return false;
    rta::net::LibAlbum alb;
    // 快路径：专辑扫描期 hasCover=1（专辑内有内嵌流/同目录封面）→ 一定有图可兜底，零 stat。
    // 这是绝大多数命中路径（/api/meta 在切歌时调用，慢卷上两次 stat 就要 10ms+）。
    if (lib.album(albumKey, alb) && alb.hasCover) return true;
    return rta::net::lib_cover_fallback_source(
               false, false,
               rta::cover::cover_has_disk_in(cover_manual_dir(), albumKey),
               rta::cover::cover_has_disk_in(cover_cache_dir(), albumKey)) !=
           rta::net::LibCoverFallback::None;
}

static std::string cover_env_host() {
    const char* v = std::getenv("RLPLAYER_COVER_HOST");
    std::string host = v ? std::string(v) : std::string();
    while (!host.empty() && (host.back() == ' ' || host.back() == '/')) host.pop_back();
    return host;                              // 空 = 用网易官方域名
}

// 落盘正缓存：先写 .part，再 rename（同卷原子）。
// 返回空串 = 成功；非空 = 人话原因。
// 图片魔数 → Content-Type（不信任 URL 后缀）。抽成纯函数是为了能被离线判据钉住：
// 只认 PNG/JPEG 的旧实现会把 WebP/GIF 头像判坏图回 502（2026-11-17 曲库审计）。
static const char* image_content_type_by_magic(const unsigned char* b, size_t n) {
    if (n >= 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') return "image/png";
    if (n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) return "image/jpeg";
    if (n >= 12 && std::memcmp(b, "RIFF", 4) == 0 && std::memcmp(b + 8, "WEBP", 4) == 0) return "image/webp";
    if (n >= 6 && std::memcmp(b, "GIF", 3) == 0) return "image/gif";
    return nullptr;
}

static std::string cover_write_atomic(const std::string& key, const std::vector<unsigned char>& body,
                                      bool manual = false) {
    // 同名 .part 不允许并发写入，锁只包本地落盘，不包网络/抽图。
    static std::mutex writeMtx;
    std::lock_guard<std::mutex> lock(writeMtx);
    const rta::cover::CoverPaths pp = rta::cover::cover_paths_in(
        manual ? cover_manual_dir() : cover_cache_dir(), key);
    std::error_code ec;
    fs::create_directories(fs::u8path(pp.dir), ec);
    {
        std::ofstream f(fs::u8path(pp.part), std::ios::binary | std::ios::trunc);
        if (!f) return "无法写入 covercache（目录/权限？）";
        f.write(reinterpret_cast<const char*>(body.data()), (std::streamsize)body.size());
        f.flush();
        if (!f) return "covercache 写入失败（磁盘满？）";
    }
    // POSIX 上 rename(2) 同卷替换是原子的；fs::rename 在目标存在时也直接替换
    // （与 Windows 不同，POSIX 不需要 MOVEFILE_REPLACE_EXISTING）。
    std::error_code em;
    fs::rename(fs::u8path(pp.part), fs::u8path(pp.jpg), em);
    if (em) { std::error_code e2; fs::remove(fs::u8path(pp.part), e2); return "改名失败：" + em.message(); }
    std::error_code el;
    fs::remove(fs::u8path(pp.none), el);       // 有图了，旧负缓存作废
    if (manual) {
        // 2026-11-17（曲库审计已证实）：/api/cover/reset 会写 <jpg>.source.json，
        // 而手动上传封面时从不删它 ⟹ resetDeclared 永远为真，之后再怎么换封面都不生效。
        // 成功写入手动封面必须同时作废该重置标记。
        std::error_code emk;
        fs::remove(fs::u8path(pp.jpg + ".source.json"), emk);
    }
    return std::string();
}

// 一张待抓的专辑（**深拷贝**自库快照：后台线程绝不回头读 Library 单例）
struct CoverJob { std::string key, name, artist, term; };

// 一轮预热内共享的「查询词 → 封面 URL」缓存。
// 为什么需要：同一张碟常因为标签差异被拆成多条，第二轮（只按专辑名）的查询词在重复专辑
// 之间**完全相同**。不去重就要把同一个词打十几次，既慢又容易触发对方限流。
// 值 "" = 查过但没有。
struct CoverTermCache {
    std::mutex mtx;
    std::unordered_map<std::string, std::string> pic;
};

// 后台专用：真正去网上取一张封面并落盘。
// 返回值只用于统计：Hit = 拿到并写盘；Miss = 服务器确实没有（写 .none）；Fail = 瞬态失败（不写 .none）。
enum class CoverOutcome { Hit, Miss, Fail };

static CoverOutcome cover_fetch(const CoverJob& job, CoverTermCache& tc,
                                std::string* detail, long long* bytesOut) {
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsed_ms = [&]() {
        return (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - t0).count();
    };
    const rta::cover::CoverPaths pp = cover_paths(job.key);
    std::string pic, err;
    bool transient = false;      // 瞬态失败（超时/断网/异常）⟹ 不写 7 天负缓存

    try {
        // 两跳搜索：① "专辑名 艺术家"  ② 只 "专辑名"。
        // 为什么要第二跳：artist 是目录名/同人社团名时，把艺术家拼进去会**降低**召回 ——
        //   上游实测 172 张无封面专辑里，带艺术家搜索命中 61，只按专辑名搜索能命中 66 张"完全同名"。
        struct Try { std::string term, note; };
        std::vector<Try> tries;
        if (!job.term.empty()) tries.push_back({job.term, "album+artist"});
        if (!job.name.empty() && job.name != job.term) tries.push_back({job.name, "album"});
        std::string host = cover_env_host();
        if (host.empty()) host = "https://music.163.com";
        const std::string surl = host + "/api/search/get";
        const std::vector<std::string> hdr = {
            "User-Agent: Mozilla/5.0",
            "Referer: https://music.163.com/",
        };
        if (tries.empty()) err = "搜索词为空（专辑名与艺术家都没有）";
        for (const auto& at : tries) {
            const int remain = rta::cover::kCoverBudgetMs - elapsed_ms();
            if (remain <= 0) { err = "预算耗尽（搜索前）"; transient = true; break; }
            bool have = false;
            std::string cached;
            {
                std::lock_guard<std::mutex> lk(tc.mtx);
                auto it = tc.pic.find(at.term);
                if (it != tc.pic.end()) { cached = it->second; have = true; }
            }
            if (have) {
                if (!cached.empty()) { pic = cached; break; }
                err = "search(" + at.note + ") 无 picUrl";
                continue;
            }
            const int to = remain < rta::cover::kCoverSearchMs ? remain : rta::cover::kCoverSearchMs;
            const std::string body = "s=" + rta::cover::cover_pct_encode(at.term) + "&type=10&limit=5&offset=0";
            auto sr = rta::net::http_post(surl, body, hdr, "application/x-www-form-urlencoded", to);
            if (sr.ok && sr.status == 200) {
                const std::string js(sr.body.begin(), sr.body.end());
                const std::string got = rta::cover::cover_pick_pic(js, job.name, job.artist);
                {
                    std::lock_guard<std::mutex> lk(tc.mtx);
                    if (tc.pic.size() < 8192) tc.pic[at.term] = got;
                }
                if (!got.empty()) { pic = got; break; }
                err = "search(" + at.note + ") 无 picUrl";
            } else {
                err = "search(" + at.note + ") HTTP " + std::to_string(sr.status) + " " + sr.error;
                transient = (sr.status == 0 || sr.status == 429 || sr.status >= 500);
                if (transient) break;      // 断网/超时：第二跳也一定失败，别再浪费一个超时
            }
        }
        if (!pic.empty()) {
            const int remain = rta::cover::kCoverBudgetMs - elapsed_ms();
            if (remain > 0) {
                const int to = remain < rta::cover::kCoverDownloadMs ? remain : rta::cover::kCoverDownloadMs;
                auto ir = rta::net::http_get(pic,
                                             {"User-Agent: Mozilla/5.0", "Referer: https://music.163.com/"}, to);
                if (ir.ok && ir.status == 200 && rta::cover::cover_accept_bytes(ir.body)) {
                    const std::string werr = cover_write_atomic(job.key, ir.body);
                    if (!werr.empty()) throw std::runtime_error(werr);
                    if (detail) *detail = pic;
                    if (bytesOut) *bytesOut = (long long)ir.body.size();
                    return CoverOutcome::Hit;
                }
                if (ir.ok && ir.status == 200) {
                    // 200 但不是图（错误页/防盗链 HTML）或太小 ⟹ 这是**服务器给了内容**的确定性结论，
                    // 不是瞬态失败。但也不能当"没有封面"写 7 天负缓存（下一轮可能就好），
                    // 上游口径：归为 transient（只计 fail，不写 .none）。
                    err = ir.body.size() < rta::cover::kCoverMinBytes
                              ? ("图片太小 " + std::to_string(ir.body.size()) + "B")
                              : ("不是图片（首字节 " + std::to_string(ir.body.empty() ? 0 : (int)ir.body[0]) + "）");
                    transient = true;
                } else {
                    err = "download HTTP " + std::to_string(ir.status) + " " + ir.error;
                    transient = (ir.status == 0 || ir.status == 429 || ir.status >= 500);
                }
            } else {
                err = "预算耗尽（下载前）";
                transient = true;
            }
        }
    } catch (const std::exception& e) {
        err = std::string("exception: ") + e.what();
        transient = true;
    } catch (...) {
        err = "exception: unknown";
        transient = true;
    }

    if (!transient) {
        try {
            std::error_code ec;
            fs::create_directories(fs::u8path(pp.dir), ec);
            std::ofstream f(fs::u8path(pp.none), std::ios::binary | std::ios::trunc);
        } catch (...) {}
    }
    if (detail) *detail = err + " ms=" + std::to_string(elapsed_ms());
    return transient ? CoverOutcome::Fail : CoverOutcome::Miss;
}

// 一轮预热的共享状态：jobs 是**深拷贝**的名单（线程绝不回头读 Library 单例），
// 计数全原子；lastName 用短锁保护（progress 端点只在这里排队，一次字符串拷贝）。
struct CoverBg {
    std::vector<CoverJob> jobs;
    CoverTermCache terms;                      // 查询词去重（同一专辑名只打一次网易）
    std::atomic<size_t> next{0};
    std::atomic<int> hit{0}, miss{0}, fail{0};
    std::atomic<bool> running{true};
    std::mutex lastMtx;
    std::string last;
};
static std::mutex g_cover_bg_mtx;
static std::shared_ptr<CoverBg> g_cover_bg;
static std::atomic<size_t> g_cover_active{0};      // 当前在跑的预热轮数（0 或 1）

static void cover_bg_worker(std::shared_ptr<CoverBg> bg) {
    for (;;) {
        if (g_shutdown.load()) return;             // 退出中：不再开工（detach 掉也安全）
        const size_t i = bg->next.fetch_add(1);
        if (i >= bg->jobs.size()) return;
        const CoverJob job = bg->jobs[i];          // 拷贝：下面只碰局部 + 网络 + 文件系统
        {
            std::lock_guard<std::mutex> lk(bg->lastMtx);
            bg->last = job.name.empty() ? job.term : job.name;
        }
        std::string detail;
        long long got = 0;
        const CoverOutcome oc = cover_fetch(job, bg->terms, &detail, &got);
        switch (oc) {
        case CoverOutcome::Hit:
            bg->hit.fetch_add(1);
            play_log("COVERBG hit key=" + job.key + " name=" + job.name + " bytes=" + std::to_string(got) +
                     " url=" + detail);
            break;
        case CoverOutcome::Miss:
            bg->miss.fetch_add(1);
            play_log("COVERBG miss key=" + job.key + " name=" + job.name + " " + detail);
            break;
        default:
            bg->fail.fetch_add(1);
            play_log("COVERBG fail key=" + job.key + " name=" + job.name + " " + detail);
            break;
        }
    }
}

// 起一轮预热。返回 true = 已排队；false = 上一轮还在跑 / 名单为空（都不排队）。
static bool cover_bg_start(std::vector<CoverJob> jobs) {
    if (jobs.empty()) return false;
    size_t expect = 0;
    if (!g_cover_active.compare_exchange_strong(expect, 1)) return false;
    auto bg = std::make_shared<CoverBg>();
    bg->jobs = std::move(jobs);
    const size_t total = bg->jobs.size();
    {
        std::lock_guard<std::mutex> lk(g_cover_bg_mtx);
        g_cover_bg = bg;
    }
    std::thread([bg, total]() {
        std::vector<std::thread> ws;
        ws.reserve((size_t)rta::cover::kCoverBgConcurrency);
        for (int k = 0; k < rta::cover::kCoverBgConcurrency; ++k)
            ws.emplace_back([bg]() { cover_bg_worker(bg); });
        for (auto& t : ws) if (t.joinable()) t.join();
        bg->running.store(false);
        play_log("COVERBG done hit=" + std::to_string(bg->hit.load()) +
                 " miss=" + std::to_string(bg->miss.load()) +
                 " fail=" + std::to_string(bg->fail.load()) +
                 " total=" + std::to_string(total));
        g_cover_active.store(0);      // 先放行下一轮，再让 shared_ptr 释放名单
    }).detach();
    return true;
}

// 待抓名单（**请求线程**里构建：只读库 + 读目录，不发网络、不下载）。
// 已有正缓存 / 负缓存未过期 的专辑直接跳过 ⟹ queued 与 total 就是"真的还要联网"的张数。
static std::vector<CoverJob> cover_build_queue(const std::vector<std::string>& onlyKeys) {
    std::vector<CoverJob> out;
    auto& lib = Library::instance();
    if (!onlyKeys.empty()) {
        for (const auto& k : onlyKeys) {
            rta::net::LibCoverTerm t;
            if (!lib.albumCoverTerm(k, t)) continue;   // 键不存在：忽略（别把队列撑成假进度）
            if (cover_has_disk(t.key)) continue;       // 已有网图缓存
            out.push_back({t.key, t.name, t.artist, t.term});
        }
        return out;
    }
    for (const auto& t : lib.albumsWithoutCover()) {
        if (cover_has_disk(t.key)) continue;           // 已经抓到了
        if (cover_neg_fresh(t.key)) continue;          // 7 天内确认为"没有"，别每天重打
        out.push_back({t.key, t.name, t.artist, t.term});
    }
    return out;
}

// 列表端点用：一张专辑的封面来源。只信扫描时算好的 hasCover 标志 + 一次 stat，绝不触发 ffmpeg。
static const char* cover_src_of(const std::string& key, bool hasCover) {
    if (hasCover) return "embed";
    if (cover_has_disk(key)) return "net";
    return "none";
}

// ---------------- 20 段参数均衡 PEQ（261024-02 #6）----------------
// 全局单例：HTTP 线程改参数（热更新），播放线程处理音频；引擎内部互斥 + 128 样本交叉淡入。
// （g_peq 本体声明在文件靠前的 g_ps 附近 —— 播放线程代码在它之前就要用。）

static std::string peq_current_path()  { return path_in_exe_dir("rlplayer-peq.txt"); }
static std::string peq_mode_path(const std::string& mode) {
    const std::string fn = std::string("rlplayer-peq-") + normalize_uimode_id(mode) + ".txt";
    return path_in_exe_dir(fn.c_str());
}
static std::string peq_presets_path()  { return path_in_exe_dir("rlplayer-peq-presets.txt"); }
static std::string active_uimode_from_conf() {
    const auto conf = load_conf_map();
    const auto it = conf.find("uimode");
    return (it != conf.end()) ? normalize_uimode_id(it->second) : std::string("listen");
}

// 用户预设文件格式：每个预设一段
//   [预设名]
//   preamp=...
//   band=1,PK,20,0.0,1.41
static bool peq_load_presets_file(std::map<std::string, rta::dsp::PeqSettings>& out) {
    std::ifstream f(peq_presets_path());
    if (!f) return false;
    std::string line, cur, body;
    auto flush = [&]() {
        if (cur.empty() || body.empty()) return;
        rta::dsp::PeqSettings s;
        std::string err;
        if (rta::dsp::peq_from_text(body, s, &err)) { s.presetName = cur; out[cur] = s; }
        body.clear();
    };
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
            flush();
            cur = line.substr(1, line.size() - 2);
        } else {
            body += line; body += '\n';
        }
    }
    flush();
    return true;
}

static bool peq_save_presets_file(const std::map<std::string, rta::dsp::PeqSettings>& presets) {
    std::ofstream f(peq_presets_path(), std::ios::trunc);
    if (!f) return false;
    f << "# rlplayer PEQ presets v1\n";
    for (const auto& kv : presets) {
        rta::dsp::PeqSettings s = kv.second;
        s.presetName = kv.first;
        f << "[" << kv.first << "]\n" << rta::dsp::peq_to_text(s);
    }
    return true;
}

static std::vector<std::string> peq_all_preset_names() {
    std::vector<std::string> names = rta::dsp::peq_builtin_preset_names();
    std::map<std::string, rta::dsp::PeqSettings> user;
    peq_load_presets_file(user);
    for (const auto& kv : user) {
        bool dup = false;
        for (const auto& n : names) if (n == kv.first) dup = true;
        if (!dup) names.push_back(kv.first);
    }
    return names;
}

static bool peq_read_file_to(const std::string& path, rta::dsp::PeqSettings& out) {
    std::ifstream f(path);
    if (!f) return false;
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    rta::dsp::PeqSettings parsed;
    std::string err;
    if (!rta::dsp::peq_from_text(text, parsed, &err)) return false;
    out = parsed;
    return true;
}

static bool peq_write_file_from(const std::string& path, const rta::dsp::PeqSettings& s) {
    std::ofstream f(path, std::ios::trunc);
    if (!f) return false;
    f << rta::dsp::peq_to_text(s);
    f.flush();
    return f.good();
}

static void peq_load_current() {
    if (!g_peq) g_peq = std::make_shared<rta::dsp::PeqEngine>();
    const std::string mode = active_uimode_from_conf();
    rta::dsp::PeqSettings s = rta::dsp::peq_flat_settings();
    if (!peq_read_file_to(peq_mode_path(mode), s)) {
        if (mode == "listen") (void)peq_read_file_to(peq_current_path(), s);
    }
    g_peq->set_settings(s);
}

static bool peq_save_current(const rta::dsp::PeqSettings& s) {
    const std::string mode = active_uimode_from_conf();
    const bool okCur = peq_write_file_from(peq_current_path(), s);
    const bool okMode = peq_write_file_from(peq_mode_path(mode), s);
    return okCur && okMode;
}

static void switch_peq_for_mode(const std::string& oldModeRaw, const std::string& newModeRaw) {
    const std::string oldMode = normalize_uimode_id(oldModeRaw);
    const std::string newMode = normalize_uimode_id(newModeRaw);
    if (oldMode == newMode) return;
    if (!g_peq) {
        g_peq = std::make_shared<rta::dsp::PeqEngine>();
        rta::dsp::PeqSettings initS = rta::dsp::peq_flat_settings();
        if (!peq_read_file_to(peq_mode_path(oldMode), initS) && oldMode == "listen") {
            (void)peq_read_file_to(peq_current_path(), initS);
        }
        g_peq->set_settings(initS);
    }
    (void)peq_write_file_from(peq_mode_path(oldMode), g_peq->settings());
    rta::dsp::PeqSettings nextS = rta::dsp::peq_flat_settings();
    (void)peq_read_file_to(peq_mode_path(newMode), nextS);
    g_peq->set_settings(nextS);
    (void)peq_write_file_from(peq_current_path(), nextS);
}

// 解析 UI 提交的 bands= 紧凑串：序号,类型,频率,增益,Q[,off];...
static bool peq_parse_bands_param(const std::string& val, std::vector<rta::dsp::PeqBand>& out) {
    out.clear();
    std::istringstream is(val);
    std::string item;
    while (std::getline(is, item, ';')) {
        if (item.empty()) continue;
        rta::dsp::PeqBand b;
        char type[8] = {0};
        double f = 1000.0, g = 0.0, q = 1.41;
        char tail[16] = {0};
        const int n = std::sscanf(item.c_str(), "%*d,%7[^,],%lf,%lf,%lf,%15s", type, &f, &g, &q, tail);
        if (n < 4) return false;
        rta::dsp::PeqBandType t;
        if (!rta::dsp::peq_band_type_from_name(type, t)) t = rta::dsp::PeqBandType::Peak;
        b.type = t;
        b.freq = std::min(std::max(f, 10.0), 20000.0);
        b.gainDb = std::min(std::max(g, -24.0), 24.0);
        b.q = std::min(std::max(q, 0.1), 20.0);
        b.enabled = !(std::string(tail).find("off") != std::string::npos);
        out.push_back(b);
    }
    return !out.empty();
}

// 当前 PEQ 状态 JSON（含预设名列表；withCurve 时附带 20Hz~20kHz 对数 160 点频响）
static std::string peq_state_json(bool withCurve) {
    if (!g_peq) peq_load_current();
    const rta::dsp::PeqSettings s = g_peq->settings();
    const double fs = g_peq->sample_rate();
    std::ostringstream j;
    j << "{\"ok\":true,\"bypass\":" << (s.bypass ? 1 : 0)
      << ",\"preamp\":" << s.preampDb
      << ",\"name\":\"" << jesc(s.presetName) << "\""
      << ",\"fs\":" << fs
      << ",\"bands\":[";
    for (size_t i = 0; i < s.bands.size(); ++i) {
        const auto& b = s.bands[i];
        if (i) j << ",";
        j << "{\"i\":" << (i + 1) << ",\"on\":" << (b.enabled ? 1 : 0)
          << ",\"type\":\"" << rta::dsp::peq_band_type_name(b.type) << "\""
          << ",\"freq\":" << b.freq << ",\"gain\":" << b.gainDb << ",\"q\":" << b.q << "}";
    }
    j << "],\"presets\":[";
    const auto names = peq_all_preset_names();
    for (size_t i = 0; i < names.size(); ++i) {
        if (i) j << ",";
        j << "\"" << jesc(names[i]) << "\"";
    }
    j << "]";
    if (withCurve) {
        const int N = 160;
        j << ",\"points\":[";
        for (int i = 0; i < N; ++i) {
            const double t = (double)i / (double)(N - 1);
            const double f = 20.0 * std::pow(1000.0, t);   // 20Hz → 20kHz
            if (i) j << ",";
            j << "[" << f << "," << rta::dsp::peq_response_db(s, fs, f) << "]";
        }
        j << "]";
    }
    j << "}";
    return j.str();
}

// ---------------- 采集 / 直通监听状态与后台线程 (ROADMAP P4b) ----------------
struct InputSessionState {
    std::mutex mtx;
    std::mutex joinMtx;
    std::thread th;
    std::atomic<bool> running{false};
    std::atomic<bool> stopFlag{false};

    std::string mode = "null"; // "record" | "monitor" | "null"
    std::string device;
    uint32_t rate = 0;
    int channels = 0;
    double seconds = 0.0;
    uint64_t frames = 0;
    double water = 0.0;
    uint64_t overflow = 0;
    uint64_t underflow = 0;
    long long posClips = 0;
    long long negClips = 0;
    std::string outFile;
    double rmsDb = -999.0;
    double peakDb = -999.0;
    std::string error;

    void reap() {
        std::lock_guard<std::mutex> lk(joinMtx);
        if (!running.load() && th.joinable()) {
            th.join();
        }
    }

    void stop() {
        stopFlag.store(true);
        std::lock_guard<std::mutex> lk(joinMtx);
        if (th.joinable()) {
            th.join();
        }
        running.store(false);
    }
};
static InputSessionState g_inputSession;

static void stop_runtime_flags_on_shutdown() {
    g_upnpQueueActive.store(false);
    g_upnpPlayer.store(false);
    g_inputSession.stopFlag.store(true);
    health_cancel_current();
    {
        std::lock_guard<std::mutex> lk(g_wfTokenMtx);
        if (g_wfToken) g_wfToken->store(true);
    }
}

static std::string default_recording_path() {
    // 2026-10-25（默认目录纠正）：原来固定写 path_in_exe_dir("recordings")，
    // 在 macOS 上就是 RLPlayer.app/Contents/MacOS/recordings —— **包内不可写**
    // （应用包是只读签名体，SIP 与代码签名都会拒绝写入），录制必然失败。
    // 现在优先落到 data_dir（~/Library/Application Support/RLPlayer/recordings），
    // 那是 macOS 上唯一正确的位置；只有在 data_dir 不可用时才退回 exe 目录（便携场景）。
    std::string recDir;
    const std::string dataDir = rta::platform::data_dir_utf8();
    if (!dataDir.empty()) recDir = dataDir + "/recordings";
    if (recDir.empty()) recDir = path_in_exe_dir("recordings");

    std::error_code ec;
    fs::create_directories(fs::u8path(recDir), ec);
    if (ec || !fs::is_directory(fs::u8path(recDir), ec)) {
        // 建不出来就退回临时目录，绝不返回一个写不进去的路径（否则用户录完才发现全丢）。
        const std::string tmp = rta::platform::temp_dir_utf8();
        recDir = tmp + "rlplayer-recordings";
        fs::create_directories(fs::u8path(recDir), ec);
    }
    auto t = std::time(nullptr);
    auto tm = *std::localtime(&t);
    char buf[64];
    std::strftime(buf, sizeof(buf), "cap-%Y%m%d-%H%M%S.wav", &tm);
    return recDir + "/" + buf;
}

// 2026-10-25：原 WASAPI 采集线程（Windows 专属）已随平台删除。
// 能力未丢：macOS 侧由下方 input_worker_mac（CoreAudioInput）等价实现，
// 主体逻辑同构（读取/统计/状态上报/结束写 WAV），仅直通监听用 CoreAudioSink。

// ---------------- macOS 采集 worker（§13.13）----------------
// 主体逻辑与 Windows 的 input_worker_func 同构（读取/统计/状态上报/结束写 WAV）；
// 差异只有直通监听：mac 用 CoreAudioSink（int32 低位对齐语义），float→int32 转换后写入
// ——监听本就声明非 bit-perfect（§10 语义），float32 域承载 -144 dB 级转换噪声。
static void input_worker_mac(std::shared_ptr<rta::platform::CoreAudioInput> cap,
                             std::shared_ptr<CoreAudioSink> monitorOut,
                             std::string mode, std::string outFile, double maxSeconds) {
    const uint32_t rate = cap->rate();
    const int channels = cap->channels();
    const size_t totalTargetFrames = (maxSeconds > 0.0) ? (size_t)(maxSeconds * (double)rate) : 0;

    std::vector<float> recorded;
    if (mode == "record" && totalTargetFrames > 0)
        recorded.reserve(totalTargetFrames * (size_t)channels);

    std::vector<float> chunk(2048 * (size_t)channels);
    std::vector<int32_t> mon;
    size_t recordedFrames = 0;

    while (!g_inputSession.stopFlag.load()) {
        if (totalTargetFrames > 0 && recordedFrames >= totalTargetFrames) break;
        size_t want = 2048;
        if (totalTargetFrames > 0 && recordedFrames + want > totalTargetFrames)
            want = totalTargetFrames - recordedFrames;

        const size_t n = cap->read_available(chunk.data(), want);
        if (n > 0) {
            if (mode == "record")
                recorded.insert(recorded.end(), chunk.begin(), chunk.begin() + n * (size_t)channels);
            recordedFrames += n;

            double sumSq = 0.0, maxPeak = 0.0;
            uint64_t batchPosClips = 0, batchNegClips = 0;
            const size_t totalSamples = n * (size_t)channels;
            for (size_t i = 0; i < totalSamples; ++i) {
                const float v = chunk[i];
                if (v >= 1.0f) ++batchPosClips;
                else if (v <= -1.0f) ++batchNegClips;
                const double a = std::fabs((double)v);
                if (a > maxPeak) maxPeak = a;
                sumSq += (double)v * (double)v;
            }
            const double rms = std::sqrt(sumSq / (double)(totalSamples ? totalSamples : 1));
            const double rmsDb = (rms > 1e-12) ? 20.0 * std::log10(rms) : -999.0;
            const double peakDb = (maxPeak > 1e-12) ? 20.0 * std::log10(maxPeak) : -999.0;

            if (monitorOut) {
                mon.resize(n * (size_t)channels);
                for (size_t i = 0; i < mon.size(); ++i)
                    mon[i] = (int32_t)std::lround((double)chunk[i] * 2147483647.0);
                size_t fed = 0;
                while (fed < n)
                    fed += monitorOut->write_one_period(mon.data() + fed * (size_t)channels, n - fed);
            }

            {
                std::lock_guard<std::mutex> lk(g_inputSession.mtx);
                g_inputSession.frames = recordedFrames;
                g_inputSession.seconds = (double)recordedFrames / (double)rate;
                g_inputSession.water = cap->water_level();
                g_inputSession.overflow = cap->overflow_count();
                g_inputSession.underflow = cap->underflow_count();
                g_inputSession.posClips += batchPosClips;
                g_inputSession.negClips += batchNegClips;
                g_inputSession.rmsDb = rmsDb;
                g_inputSession.peakDb = peakDb;
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    if (mode == "record" && !recorded.empty()) {
        if (outFile.empty()) outFile = default_recording_path();
        FILE* f = std::fopen(outFile.c_str(), "wb");
        if (f) {
            const uint32_t dataBytes = (uint32_t)(recorded.size() * sizeof(float));
            const uint32_t byteRate = rate * (uint32_t)channels * 4;
            std::vector<char> h(44);
            h[0]='R';h[1]='I';h[2]='F';h[3]='F'; h[8]='W';h[9]='A';h[10]='V';h[11]='E';
            h[12]='f';h[13]='m';h[14]='t';h[15]=' ';
            h[16]=16; h[20]=3; h[36]='d';h[37]='a';h[38]='t';h[39]='a';
            *(uint16_t*)&h[22] = (uint16_t)channels;   // nChannels（曾经写死 1：stereo 数据配 mono 头）
            *(uint32_t*)&h[4]  = 36 + dataBytes;
            *(uint32_t*)&h[24] = rate;
            *(uint32_t*)&h[28] = byteRate;
            *(uint16_t*)&h[32] = (uint16_t)channels * 4;   // blockAlign（2 字节！写 4 字节会盖掉 bitsPerSample）
            *(uint16_t*)&h[34] = 32;                        // wBitsPerSample（float32）
            *(uint32_t*)&h[40] = dataBytes;
            std::fwrite(h.data(), 1, h.size(), f);
            std::fwrite(recorded.data(), sizeof(float), recorded.size(), f);
            std::fclose(f);
            std::lock_guard<std::mutex> lk(g_inputSession.mtx);
            g_inputSession.outFile = outFile;
        } else {
            std::lock_guard<std::mutex> lk(g_inputSession.mtx);
            g_inputSession.error = "无法写入录音文件: " + outFile;
        }
    }
    if (monitorOut) monitorOut->close();
    if (cap) cap->close();
    g_inputSession.running.store(false);
}

// rlplayer-llm.conf 的可选 proxy= 行(P1.5 后备代理)。llm.h 的 LlmConfig 不带该字段
// (llm.h 不在本轮可改清单),rtaweb 侧自行解析同一文件:键名 proxy,值形如
// http://127.0.0.1:7897;# 注释/空行/trim 规则与 llm_config_load 一致。没有该行 → 空。
static std::string llm_conf_proxy_line() {
    std::ifstream f(path_in_exe_dir("rlplayer-llm.conf"), std::ios::binary);
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        size_t b = 0;
        while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
        line = line.substr(b);
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (line.substr(0, eq) == "proxy") return line.substr(eq + 1);
    }
    return "";
}

// ---- 播放日志（落盘，排查"播几秒变噪音"这类现场问题）----
// 启动器日志只有启动信息；播放格式、峰值、欠载必须由播放线程自己记，
// 否则用户发来的 launcher.log 里根本看不到"放到第几秒、什么采样率、峰值多少"。
// 位置：exe 同目录 rlplayer-playback.log；超过 4 MB 轮转。
// 轮转保留 3 份（1.0.5 改）：playback.log → .1 → .2，再轮转时最旧的 .2 被删 ——
// 旧版只有单份 .1，一盖就丢，现场排查要"上上次启动"的日志时无从找起。
static std::mutex g_playLogMx;
static void play_log(const std::string& s) {
    // Existing text prefixes stay intact; structured copy is supplementary, never recursive.
    try {
        rta::diag::Event e;
        const size_t space = s.find(' ');
        e.evt = s.substr(0, space);
        e.set_stage(rta::diag::Stage::Io);
        if (e.evt.find("DECODE") != std::string::npos) e.set_stage(rta::diag::Stage::Decode);
        else if (e.evt.find("META") != std::string::npos) e.set_stage(rta::diag::Stage::Meta);
        else if (e.evt.find("LLM") != std::string::npos) e.set_stage(rta::diag::Stage::Llm);
        else if (e.evt.find("CAST") != std::string::npos || e.evt.find("UPNP") != std::string::npos) e.set_stage(rta::diag::Stage::Upnp);
        else if (e.evt.find("LIB") != std::string::npos) e.set_stage(rta::diag::Stage::Library);
        else if (e.evt.find("ROOM") != std::string::npos) e.set_stage(rta::diag::Stage::Room);
        else if (e.evt.find("PIPE") != std::string::npos || e.evt.find("DSP") != std::string::npos) e.set_stage(rta::diag::Stage::Dsp);
        if (e.evt == "DEVICE_LOST") e.set_code(rta::diag::find_code("io.device_lost"));
        else if (e.evt == "RENDERFAIL") e.set_code(rta::diag::find_code(s.find("STARVING") != std::string::npos ? "io.underrun" : "io.stalled"));
        else if (e.evt == "WFAIL") e.set_code(rta::diag::find_code("io.write_failed"));
        e.str("detail", s);
        // Extract only numeric/boolean evidence, never infer a cause from arbitrary prose.
        std::istringstream parts(s); std::string word;
        static const std::set<std::string> numeric = {"rate","bits","ch","channels","frames","ms","pos","pad","peak","clip","dry","dryms","wr","w0","per","bf","ev","evint","prod","t","underrun","elapsed_ms","requested_rate","actual_rate","bufferFrames","attempt"};
        while (parts >> word) {
            const auto eq = word.find('='); if (eq == std::string::npos) continue;
            const std::string key=word.substr(0,eq), value=word.substr(eq+1);
            if (!numeric.count(key) || value.empty()) continue;
            char* end=nullptr; const double n=std::strtod(value.c_str(),&end);
            if (end && *end=='\0' && std::isfinite(n)) e.numf(key,n);
        }
        rta::diag::diag_emit(e);
    } catch (...) { /* Diagnostics must not stop playback on allocation/IO failure. */ }
    std::lock_guard<std::mutex> lk(g_playLogMx);
    const std::string p = path_in_exe_dir("rlplayer-playback.log");
    std::error_code ec;
    const bool needBom = !fs::exists(p, ec) || fs::file_size(p, ec) == 0;
    std::ofstream f(p, std::ios::app | std::ios::binary);
    if (!f) return;
    if (needBom) f.write("\xEF\xBB\xBF", 3);   // Notepad 才能正确识别中文
    // 本地时间戳（原 Windows 用 SYSTEMTIME/GetLocalTime；chrono 等价跨平台）
    {
        const std::time_t nowT = std::time(nullptr);
        std::tm lt{};
        localtime_r(&nowT, &lt);
        const auto ms = (int)(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count() % 1000);
        char ts[64];
        std::snprintf(ts, sizeof(ts), "%04d-%02d-%02d %02d:%02d:%02d.%03d ",
                      lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                      lt.tm_hour, lt.tm_min, lt.tm_sec, ms);
        f << ts;
    }
    f << rta::diag::redact_text(s, nullptr, false) << "\n";
}
static void play_log_rotate() {
    const std::string p = path_in_exe_dir("rlplayer-playback.log");
    std::error_code ec;
    const auto sz = fs::file_size(p, ec);
    if (ec || sz <= 4u * 1024u * 1024u) return;
    const std::string p1 = p + ".1", p2 = p + ".2";
    std::error_code eDel, eR1, eR2;
    fs::remove(p2, eDel);          // 最旧的一份出队（保留 3 份：当前 + .1 + .2）
    fs::rename(p1, p2, eR1);
    fs::rename(p, p1, eR2);
}

// ---------------- 元数据补全(播放触发 + /api/enrich 共用) ----------------
// P1.5 注册表化:数据源开关按注册表逐源存 metasrc_<id>(metasrc_qq/...)。
// 读侧:旧键 metaqq/metanetease/metaitunes/metalrclib 若存在则迁移读取(只读不写,
// 写侧只写新键);metaon 总开关、metallm 不变。每次现读文件 —— 设置改完立即生效。
// POST 白名单见 /api/settings。
struct MetaSettings {
    bool on = true;                          // metaon 总开关
    bool llm = true;                         // metallm
    bool summary = false;                    // metasummary 默认 0（成本策略：显式开启）
    bool aiFill = false;                     // 1.1.4-beta4 metaaifill：AI 辅助爬取封面歌词，默认 0
    std::map<std::string, bool> srcOn;       // 注册表 id → 开关(缺省 true)
    // 2026-11-07（1.1.4-beta3）：数据源顺序。metasrcorder=qq,netease,... 逗号分隔；
    // 空 = 用 provider.h 里的默认顺序（pv_default_order，与改造前的链顺序等价）。
    // 规范化（去未知 id / 补全缺项 / 去重）统一走 rta::meta::pv_parse_order。
    std::string order;
};
static bool meta_bool_val(const std::string& v) {
    return v == "1" || v == "true" || v == "on";
}
static MetaSettings meta_settings_load() {
    MetaSettings ms;
    std::map<std::string, std::string> legacy;      // 旧键 metaqq/... 的值(迁移读取用)
    std::ifstream f(path_in_exe_dir("rlplayer-settings.conf"));
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t e = line.find('=');
        if (e == std::string::npos) continue;
        const std::string k = line.substr(0, e);
        const std::string v = line.substr(e + 1);
        if      (k == "metaon")      ms.on      = meta_bool_val(v);
        else if (k == "metallm")     ms.llm     = meta_bool_val(v);
        else if (k == "metasummary") ms.summary = meta_bool_val(v);
        else if (k == "metaaifill")  ms.aiFill  = meta_bool_val(v);   // 1.1.4-beta4 AI 辅助爬取
        else if (k.rfind("metasrc_", 0) == 0) ms.srcOn[k.substr(8)] = meta_bool_val(v);
        else if (k == "metasrcorder") ms.order = rta::meta::pv_order_join(rta::meta::pv_parse_order(v));
        else if (k == "metaqq")      legacy["qq"]      = v;
        else if (k == "metanetease") legacy["netease"] = v;
        else if (k == "metaitunes")  legacy["itunes"]  = v;
        else if (k == "metalrclib")  legacy["lrclib"]  = v;
    }
    // 补全:注册表逐源,新键未写且旧键存在 → 迁移;两者都没有 → 缺省开
    for (const rta::meta::ProviderDesc& pd : rta::meta::provider_registry()) {
        if (ms.srcOn.count(pd.id) != 0) continue;
        const auto it = legacy.find(pd.id);
        ms.srcOn[pd.id] = (it == legacy.end()) ? true : meta_bool_val(it->second);
    }
    return ms;
}
static rta::meta::EnrichOpts meta_opts_from_settings() {
    const MetaSettings ms = meta_settings_load();
    rta::meta::EnrichOpts o;
    o.srcOn = ms.srcOn;
    o.order = ms.order;
    o.llm = ms.llm;
    o.aiFill = ms.aiFill;                // 1.1.4-beta4 AI 辅助爬取开关透传给 enrich
    // 功能4：llm 配置固定读 exe 同目录（界面 /api/llm 写的就是这一份）
    o.llmConfPath = path_in_exe_dir("rlplayer-llm.conf");
    // 挂入全局退出标志：g_shutdown 是静态全局对象，生命周期覆盖整个进程，安全
    o.cancel = &g_shutdown;
    return o;
}

// 播放触发的后台补全:metaon 关 → 直接回;同一文件在途(inFlight)不重复起线程。
// enrich_track 自带全链路降级,线程内任何失败只影响该文件的 note,不影响播放。
static void meta_on_play(const std::string& file) {
    const MetaSettings ms = meta_settings_load();
    // F1：后台线程入口同样校验 —— 端点层已挡，这里防的是旧队列/外部写入的坏路径
    //（enrich_track 链路 meta_path_of 用 u8string→fs::path，后台线程抛异常=整进程终止）。
    if (!ms.on || file.empty()) return;
    if (!valid_utf8(file)) { utf8_path_reject(file); return; }
    static std::mutex s_metaMx;
    static std::set<std::string> s_inFlight;
    {
        std::lock_guard<std::mutex> lk(s_metaMx);
        if (s_inFlight.count(file) != 0) return;    // 在途:本曲已在补全,不重复
        s_inFlight.insert(file);
    }
    // 必须在派发线程之前登记，否则 shutdown 可能在 worker 尚未开始时误判已归零。
    auto guard = std::make_shared<BgJobGuard>();
    if (!guard->active()) {
        std::lock_guard<std::mutex> lk(s_metaMx);
        s_inFlight.erase(file);
        return;
    }
    std::thread([file, ms, guard, rid=rta::diag::current_rid()] {
        rta::diag::ScopedRid diagRid(rid);
        rta::net::HttpCancellationScope httpCancel(&g_shutdown);
        rta::meta::EnrichOpts o;
        o.srcOn = ms.srcOn; o.order = ms.order; o.llm = ms.llm; o.aiFill = ms.aiFill;
        o.llmConfPath = path_in_exe_dir("rlplayer-llm.conf");
        // EnrichOpts 是值拷贝进 lambda，但 cancel 指针指向全局对象 g_shutdown，
        // 生命周期覆盖整个进程，后台线程安全访问
        o.cancel = &g_shutdown;
        try {
            rta::meta::enrich_track(file, false, o);
        } catch (...) {}
        { std::lock_guard<std::mutex> lk(s_metaMx); s_inFlight.erase(file); }
    }).detach();
}

// ---------------- 标签写回(P2;/api/writeback 三端点共用状态) ----------------
// POST /api/writeback {"apply":true} 起后台线程跑 writeback_library,立即返回;
// GET /api/writeback/status 轮询进度。互斥量保护全部字段;进度回调在批任务线程上
// 同步到来,只做赋值。dry-run 批(POST 不带 apply:true)同样支持 —— 全流程校验但不落盘。
struct WbJob {
    std::mutex mtx;
    std::thread th;              // 当前/上一轮批任务线程(start 时收割上一轮的 join)
    bool running = false;
    bool dryRun = true;
    int done = 0, total = 0, written = 0, skipped = 0, failed = 0;
    std::string err;             // 整批级错误(如 MetaStore 目录不存在)
    std::vector<std::pair<std::string, std::string>> lastFailures;   // 截到 10 条
};
static WbJob g_wb;

// 起批;已在进行返回 false(调用端回「已在进行中」,不覆盖在跑的一轮)。
static bool writeback_start(const bool apply) {
    std::thread prev;
    {
        std::lock_guard<std::mutex> lk(g_wb.mtx);
        if (g_wb.running) return false;
        if (g_wb.th.joinable()) prev = std::move(g_wb.th);   // 收割已结束的上一轮,锁外 join
        g_wb.running = true;
        g_wb.dryRun = !apply;
        g_wb.done = g_wb.total = g_wb.written = g_wb.skipped = g_wb.failed = 0;
        g_wb.err.clear();
        g_wb.lastFailures.clear();
        g_wb.th = std::thread([apply] {
            rta::meta::WritebackOpts o;
            o.dryRun = !apply;
            o.backup = true;                 // Web 批写回固定备份(安全红线①)
            std::string err;
            const rta::meta::BatchResult br = rta::meta::writeback_library(
                o, &err,
                [](const rta::meta::BatchResult& b, const int done, const int total) {
                    std::lock_guard<std::mutex> lk(g_wb.mtx);
                    g_wb.done = done; g_wb.total = total;
                    g_wb.written = b.written; g_wb.skipped = b.skipped; g_wb.failed = b.failed;
                });
            std::lock_guard<std::mutex> lk(g_wb.mtx);
            g_wb.done = br.total; g_wb.total = br.total;
            g_wb.written = br.written; g_wb.skipped = br.skipped; g_wb.failed = br.failed;
            g_wb.err = err;
            g_wb.lastFailures = br.failureList;
            if (g_wb.lastFailures.size() > 10) g_wb.lastFailures.resize(10);
            const bool needRescan = apply && br.written > 0;
            g_wb.running = false;
            if (needRescan) {
                // 2026-11-17（曲库审计已证实）：写回标签后既不更新 tracks_ 也不重扫，
                // 专辑/曲目/搜索页会一直显示旧标签，直到用户手动重扫。
                // 这里在后台线程按需触发一次增量扫描（startScan 自带去重与上限保护）。
                rta::net::Library::instance().startScan(false);
            }
        });
    }
    if (prev.joinable()) prev.join();
    return true;
}

// GET /api/writeback 预览:纯只读扫描 MetaStore 记录,复刻 writeback_file 的
// 扩展名门与非空字段门来数「可写/跳过」,不跑 ffmpeg、不做 remux、不写任何文件
// (remux + PCM 逐位校验只发生在真正起批的 writeback_file 里)。
struct WbPreviewItem {
    std::string file;        // 音频路径(记录损坏时是 json 文件名)
    bool writable = false;
    std::string fields;      // 将写入的字段名(逗号分隔;可写时)
    std::string reason;      // 跳过原因(不可写时)
};
struct WbPreview {
    int total = 0, writable = 0, skipped = 0;
    std::string err;
    std::vector<WbPreviewItem> items;
};
static WbPreview writeback_preview_scan() {
    WbPreview w;
    const std::string baseDir = rta::meta::MetaStore::instance().baseDir();
    const fs::path tracksDir = fs::u8path(baseDir) / "tracks";
    std::error_code ec;
    if (!fs::exists(tracksDir, ec) || ec) {
        // 从未 enrich 的空库不是错误:预览如实给 0/0/0(UI toast「0 首可写,0 首跳过」)。
        // 真正起批时 writeback_library 仍会对缺失目录报错(那里"无事可做"必须说清)。
        return w;
    }
    std::vector<fs::path> jsons;
    for (fs::directory_iterator it(tracksDir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (!it->is_regular_file(e2) || e2) continue;
        const std::string name = pathToUtf8(it->path().filename());
        if (name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0) continue;
        jsons.push_back(it->path());
    }
    if (ec) { w.err = "扫描 MetaStore 记录目录失败:" + baseDir + "/tracks"; return w; }
    std::sort(jsons.begin(), jsons.end());
    for (const fs::path& jp : jsons) {
        ++w.total;
        WbPreviewItem it;
        rta::meta::TrackMeta tm;
        if (!rta::meta::writeback_load_store_record(pathToUtf8(jp), tm)) {
            it.file = pathToUtf8(jp.filename());
            it.reason = "记录解析失败/缺 path";
            ++w.skipped;
            w.items.push_back(std::move(it));
            continue;
        }
        it.file = tm.path;
        // 与 writeback_file 相同的门,只判断不落盘(DSD/ape/未知扩展/空字段/源缺失/PICTURE畸形)
        const std::string ext = rta::audio::lowerExt(tm.path);
        std::string reason;
        if (ext == ".dsf" || ext == ".dff") reason = "DSD(" + ext + ")按安全红线绝不写回";
        else if (ext == ".ape") reason = "ffmpeg 无 APE muxer,无法无损 remux";
        else if (!rta::meta::writeback_muxer(ext))
            reason = "不支持的扩展名 \"" + ext + "\"(支持 flac/mp3/ogg/opus/m4a/wma/wav/wv)";
        else if (rta::meta::writeback_collect(tm, rta::meta::writeback_vorbis_family(ext)).empty())
            reason = "无可写字段(12 个常规字段全空)";
        else {
            std::error_code e3;
            if (!fs::exists(fs::u8path(tm.path), e3) || e3) reason = "源文件不存在";
            else if (rta::meta::writeback_detect_picture_malformed(tm.path, &reason)) {
                // reason 已由纯容器头解析判定为 PICTURE 块/APIC 帧畸形
            }
        }
        if (reason.empty()) {
            it.writable = true;
            ++w.writable;
            const std::vector<rta::meta::WbField> kvs =
                rta::meta::writeback_collect(tm, rta::meta::writeback_vorbis_family(ext));
            for (size_t i = 0; i < kvs.size(); ++i) {
                if (i) it.fields += ",";
                it.fields += kvs[i].field;
            }
        } else {
            it.reason = reason;
            ++w.skipped;
        }
        w.items.push_back(std::move(it));
    }
    return w;
}

// ---------------- 收藏（曲目喜好标记，落盘到 exe 目录小 json）----------------
static std::mutex g_favMu;
static std::set<std::string> g_favFiles;
static bool g_favLoaded = false;

/// 收藏路径规范形 = **'/' 分隔**（macOS 唯一实现）。
///
/// 历史坑：这里曾是 Windows 时代的「'/' 统一成 '\\'」，Windows 平台层删掉后没改回来 ⟹
/// 收藏落盘成 `\var\folders\…`，而曲库/前端用的都是 `/var/folders/…`：
///   · 前端 FAV_SET.has(path) 永远 false ⟹ 行内心形恒空心、最爱页条目解析成整串路径；
///   · 判据侧 2026-11-13 在曲目页点心形后查 /api/fav/list 直接对不上（红出来的真故障）。
/// 读回时把旧文件的 `\\` 换回 `/`，老用户的历史收藏继续有效（不用手工迁移）。
static std::string normalize_fav_path(std::string p) {
    for (char& c : p) { if (c == '\\') c = '/'; }
    return p;
}

static void fav_load_if_needed() {
    std::lock_guard<std::mutex> lk(g_favMu);
    if (g_favLoaded) return;
    g_favLoaded = true;
    const std::string path = path_in_exe_dir("rlplayer-favs.json");
    std::error_code ec;
    if (!fs::exists(fs::u8path(path), ec)) return;
    std::ifstream f(fs::u8path(path), std::ios::binary);
    if (!f) return;
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    rta::net::Json j = rta::net::json_parse(s);
    if (j.type == rta::net::Json::Arr) {
        for (size_t i = 0; i < j.size(); ++i) {
            if (j.at(i).type == rta::net::Json::Str) {
                g_favFiles.insert(normalize_fav_path(j.at(i).s()));
            }
        }
    } else if (j.type == rta::net::Json::Obj && j.has("files") && j["files"].type == rta::net::Json::Arr) {
        const auto& arr = j["files"];
        for (size_t i = 0; i < arr.size(); ++i) {
            if (arr.at(i).type == rta::net::Json::Str) {
                g_favFiles.insert(normalize_fav_path(arr.at(i).s()));
            }
        }
    }
}

// 落盘收藏：**原子写**（tmp + rename）+ 返回是否成功。
// 2026-10-23 DEBUG：旧实现 trunc 直写且失败静默 return，exe 在 Program Files/被杀软占用时
// 会「前端弹已收藏、重启后全丢」；进程中断还会留半截 JSON 导致下次解析失败清空。
static bool fav_save_locked() {
    const std::string path = path_in_exe_dir("rlplayer-favs.json");
    const std::string tmp = path + ".tmp";
    std::string body = "{\"files\":[";
    bool first = true;
    for (const auto& file : g_favFiles) {
        if (!first) body += ",";
        first = false;
        body += "\"" + jesc(file) + "\"";
    }
    body += "]}\n";
    {
        std::ofstream f(fs::u8path(tmp), std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << body;
        if (!f.good()) return false;
    }
    std::error_code ec;
    fs::rename(fs::u8path(tmp), fs::u8path(path), ec);
    if (ec) { std::error_code ec2; fs::remove(fs::u8path(tmp), ec2); return false; }
    return true;
}

static void recent_add(const std::string& file, const std::string& title,
                       const std::string& artist, const std::string& album) {
    const std::string p = path_in_exe_dir("rlplayer-recent.txt");
    std::vector<std::string> lines;
    { std::ifstream f(p); std::string l;
      while (std::getline(f, l)) { if (!l.empty() && l.back() == '\r') l.pop_back(); if (!l.empty()) lines.push_back(l); } }
    // 去重（同一文件只留最新一条）
    std::vector<std::string> out;
    out.push_back(file + "\t" + title + "\t" + artist + "\t" + album);
    for (auto& l : lines) {
        if (l.rfind(file + "\t", 0) == 0) continue;
        out.push_back(l);
        if (out.size() >= 200) break;
    }
    std::ofstream f(p, std::ios::trunc);
    for (auto& l : out) f << l << "\n";
}

static void queue_save() {
    std::lock_guard<std::mutex> lk(g_q.mtx);
    std::ofstream f(queue_file(), std::ios::trunc);
    if (!f) return;
    f << "# RLPlayer playlist v1\n";
    f << "index=" << g_q.index << "\n";
    f << "mode=" << g_q.mode << "\n";
    // 旧键同时写一份：万一用户回滚到旧版本，repeat/shuffle 仍能读（单向兼容）
    f << "repeat=" << g_q.repeat_of() << "\n";
    f << "shuffle=" << (g_q.shuffle_of() ? 1 : 0) << "\n";
    // 队列项落盘格式：item=<路径>，CUE 分轨项再跟两个 TAB 分隔的秒数（cs/ce）。
    // 普通曲目**逐字节与旧格式相同** ⟹ 老队列文件照旧可读（读侧只在有 TAB 时才当 cue 解析）。
    for (const auto& it : g_q.items) {
        f << "item=" << it.path;
        if (it.isCue()) {
            char cb[80];
            std::snprintf(cb, sizeof(cb), "\t%.6f\t%.6f", it.cs, it.ce);
            f << cb;
        }
        f << "\n";
    }
}

static void queue_load() {
    std::ifstream f(queue_file());
    if (!f) return;
    std::lock_guard<std::mutex> lk(g_q.mtx);
    std::string line;
    g_q.items.clear();
    g_q.sqPending = false;
    g_q.sqPendingIndex = 0;
    // R-4：优先读 mode；老文件只有 repeat/shuffle 时按旧语义推导一次（单向兼容）
    bool hasMode = false;
    int  oldRepeat = 0;
    bool oldShuffle = false;
    while (std::getline(f, line)) {
        if (line.rfind("index=", 0) == 0) g_q.index = (size_t)atoi(line.c_str() + 6);
        else if (line.rfind("mode=", 0) == 0) { g_q.mode = atoi(line.c_str() + 5); hasMode = true; }
        else if (line.rfind("repeat=", 0) == 0) oldRepeat = atoi(line.c_str() + 7);
        else if (line.rfind("shuffle=", 0) == 0) oldShuffle = (atoi(line.c_str() + 8) != 0);
        else if (line.rfind("item=", 0) == 0) {
            g_q.items.push_back(item_from_line(line.substr(5)));
        }
    }
    g_q.sortBase.clear();
    if (g_q.index >= g_q.items.size()) g_q.index = 0;
    // R-4：没有 mode 键（老队列文件）⟹ 由 repeat/shuffle 推导一次（单向兼容）
    if (!hasMode) {
        if (oldShuffle)          g_q.mode = 3;
        else if (oldRepeat == 2) g_q.mode = 2;
        else if (oldRepeat == 1) g_q.mode = 1;
        else                     g_q.mode = 0;
    }
    if (g_q.mode < 0 || g_q.mode > 3) g_q.mode = 0;
    if (g_q.shuffle_of() && g_q.base.empty()) g_q.base = g_q.items;
    else if (!g_q.shuffle_of()) g_q.base.clear();
}

// ---------------- 具名保存队列（用户 261026-08 #6「保存队列 + 重命名」）----------------
// 为什么不复用 playlists\*.m3u8（/api/pl）：m3u8 装不下 CUE 区间，"保存队列"要求**原样还原整列**
//   （顺序 + cue 区间都要在），所以单独存一份带区间的 conf；风格与 rlplayer-playlist.txt 一致：
//   纯文本 / 每行 key=value / # 开头是注释 / UTF-8。
// 落盘：path_in_exe_dir("rlplayer-savedqueues.conf") ⟹ 重启后仍在（支持 RLPLAYER_STATE_DIR 隔离）。
struct SavedQueue {
    std::string name;
    std::vector<QItem> items;
};
static std::mutex g_sqMu;
static std::vector<SavedQueue> g_sqList;
static bool g_sqLoaded = false;

static std::string saved_queues_path() { return path_in_exe_dir("rlplayer-savedqueues.conf"); }

static void sq_load_if_needed() {
    std::lock_guard<std::mutex> lk(g_sqMu);
    if (g_sqLoaded) return;
    g_sqLoaded = true;
    std::ifstream f(fs::u8path(saved_queues_path()), std::ios::binary);
    if (!f) return;
    SavedQueue cur;
    bool open = false;
    auto flush = [&] {
        if (open && !cur.name.empty()) g_sqList.push_back(cur);
        cur = SavedQueue{};
        open = false;
    };
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line.rfind("name=", 0) == 0) {
            flush();
            cur.name = line.substr(5);
            open = true;
        } else if (line.rfind("item=", 0) == 0 && open) {
            cur.items.push_back(item_from_line(line.substr(5)));
        }
    }
    flush();
}

static bool sq_save_locked() {
    const std::string path = saved_queues_path();
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(fs::u8path(tmp), std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << "# RLPlayer saved queues v1\n";
        for (const auto& q : g_sqList) {
            f << "name=" << q.name << "\n";
            for (const auto& it : q.items) {
                f << "item=" << it.path;
                if (it.isCue()) {
                    char cb[80];
                    std::snprintf(cb, sizeof(cb), "\t%.6f\t%.6f", it.cs, it.ce);
                    f << cb;
                }
                f << "\n";
            }
        }
        if (!f.good()) return false;
    }
    std::error_code ec;
    fs::rename(fs::u8path(tmp), fs::u8path(path), ec);
    if (ec) { std::error_code ec2; fs::remove(fs::u8path(tmp), ec2); return false; }
    return true;
}

static std::atomic<unsigned long long> g_settingsGen{1};

// ---- 预解码槽：当前曲播放的同时，后台把下一曲解码进内存 ----
struct PreSlot {
    std::mutex mtx;
    std::thread th;
    std::atomic<bool> busy{false};
    std::string path;
    unsigned long long gen = 0;
    rta::audio::AudioBuffer buf;
};
static PreSlot g_pre;

static void invalidate_prefetch_cache() {
    g_settingsGen.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lk(g_pre.mtx);
    g_pre.path.clear();
    g_pre.gen = 0;
    g_pre.buf = rta::audio::AudioBuffer{};
}

static void prefetch_start(const std::string& path) {
    if (path.empty() || g_pre.busy.load() || g_shutdown.load(std::memory_order_relaxed)) return;
    {
        double mb = 0.0;
        if (rta::audio::should_stream_decode(path, &mb, nullptr)) {
            play_log("PREFETCH_SKIP stream file=" + path);
            return;
        }
    }
    if (g_pre.th.joinable()) g_pre.th.join();
    const unsigned long long gen = g_settingsGen.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lk(g_pre.mtx);
        if (g_pre.path == path && g_pre.gen == gen && !g_pre.buf.raw.empty()) return;
        g_pre.path = path;
        g_pre.gen = gen;
        g_pre.buf = rta::audio::AudioBuffer{};
    }
    g_pre.busy.store(true);
    g_pre.th = std::thread([path, gen]() {
        try {
            rta::audio::AudioLoadCancellationScope decodeCancel(&g_shutdown);
            apply_dsd_src_settings(params_snapshot());
            rta::audio::AudioBuffer b = read_any(path, nullptr);
            if (!g_shutdown.load(std::memory_order_relaxed)) {
                std::lock_guard<std::mutex> lk(g_pre.mtx);
                if (g_pre.path == path && g_pre.gen == gen &&
                    g_settingsGen.load(std::memory_order_acquire) == gen) {
                    g_pre.buf = std::move(b);
                }
            }
        } catch (...) { /* 预解码失败不影响正常解码 */ }
        g_pre.busy.store(false);
    });
}

static rta::audio::AudioBuffer prefetch_take(const std::string& path) {
    const unsigned long long gen = g_settingsGen.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lk(g_pre.mtx);
    if (g_pre.path == path && g_pre.gen == gen && !g_pre.buf.raw.empty()) {
        rta::audio::AudioBuffer b = std::move(g_pre.buf);
        g_pre.buf = rta::audio::AudioBuffer{};
        return b;
    }
    return rta::audio::AudioBuffer{};
}

// 从 g_params 快照同步全部「听感/DSP/播放模式/滤波/调制/EQ/IR/RG/DSD抽取」设置到下一曲参数，
// 绝不覆盖当前队列项（file/cue/remote）、设备会话（backend/device/hog/buffer/volume）或初始 seek。
static void apply_dsp_settings_snapshot(PlayParams& dst, const PlayParams& snap) {
    dst.rate             = snap.rate;
    dst.rateFamilyPolicy = snap.rateFamilyPolicy;
    dst.filter           = snap.filter;
    dst.filterNx         = snap.filterNx;
    dst.shaper           = snap.shaper;
    dst.sdmFilter        = snap.sdmFilter;
    dst.sdmFilterNx      = snap.sdmFilterNx;
    dst.phase            = snap.phase;
    dst.taps             = snap.taps;
    dst.minTapsPerInput  = snap.minTapsPerInput;
    dst.transition       = snap.transition;
    dst.atten            = snap.atten;
    dst.twoStage         = snap.twoStage;
    dst.isp              = snap.isp;
    dst.dsd              = snap.dsd;
    dst.dsdNative        = snap.dsdNative;
    dst.directSdm        = snap.directSdm;
    dst.modOrder         = snap.modOrder;
    dst.modFamily        = snap.modFamily;
    dst.modCutoff        = snap.modCutoff;
    dst.modDither        = snap.modDither;
    dst.oobGain          = snap.oobGain;
    dst.ahmBits          = snap.ahmBits;
    dst.gpuVendor        = snap.gpuVendor;
    dst.dsdKind          = snap.dsdKind;
    dst.dsdConv          = snap.dsdConv;
    dst.dsd2Stage        = snap.dsd2Stage;
    dst.eqFile           = snap.eqFile;
    dst.convIr           = snap.convIr;
    dst.convGpu          = snap.convGpu;
    dst.loudness         = snap.loudness;
    dst.rgMode           = snap.rgMode;
    dst.rgPreamp         = snap.rgPreamp;
    dst.rgPreventClip    = snap.rgPreventClip;
    dst.outChannels      = snap.outChannels;
    for (int i = 0; i < 8; ++i) dst.trim[i] = snap.trim[i];
}

// 下一首 / 手动跳曲前，把**最新设置**合进播放参数。
// 依据（2026-11-17 后端审计已证实）：POST /api/settings 落盘后，g_params 只同步了滤波/EQ 等
// 少数键，/api/skip 与自动续播直接 params_snapshot() ⟹ 改过后端/设备/采样率/DSD 的用户，
// 不手动重播就一直沿用旧参数。apply_conf_defaults_for_play 的严格绝缘清单
// （file/cue/rid/seek/srcbits/dsdnative）保证不会破坏队列项与会话状态。
static PlayParams next_track_params(const PlayParams& base) {
    std::set<std::string> none;              // 空集合 ⟹ 所有播放偏好都从 conf 兜底
    return apply_conf_defaults_for_play(base, none);
}

// ---- 队列播放线程：自动播下一首，并在播当前曲时预解码下一曲 ----
static void queue_thread(PlayParams p, size_t start) {
    auto& ps = g_ps;
    size_t idx = start;
    bool firstTrack = true;
    for (;;) {
        if (ps.stop.load()) break;

        QItem cur;
        std::string nextPath;
        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            if (g_q.items.empty()) break;
            if (idx >= g_q.items.size()) {
                if (g_q.mode == 1 || g_q.mode == 3) idx = 0;   // R-4：列表循环与随机都在末尾回绕
                else break;
            }
            cur = g_q.items[idx];
            g_q.index = idx;
            if (idx + 1 < g_q.items.size()) nextPath = g_q.items[idx + 1].path;
        }

        { std::lock_guard<std::mutex> lk(ps.mtx); ps.current = cur.path; ps.error.clear(); }
        ps.played.store(0);
        ps.total.store(0);

        if (!nextPath.empty()) prefetch_start(nextPath);   // 后台预解码下一曲

        rta::audio::AudioBuffer buf = prefetch_take(cur.path);
        // ★ 本曲的播放区间**只来自队列项**：绝不沿用上一曲的 cueStart/cueEnd。
        //   （p 是"最近一次播放参数"，同专辑内切到非 cue 曲目时必须归零，否则会少播一段。）
        PlayParams pit = p;
        if (firstTrack) {
            firstTrack = false;
        } else {
            pit.initialSeekFrac = -1.0;
            // 先按最新 conf 刷新全部播放偏好，再叠加运行中的 DSP/EQ 快照。
            pit = next_track_params(pit);
            apply_dsp_settings_snapshot(pit, params_snapshot());
        }
        pit.cueStart = cur.cs;
        pit.cueEnd   = cur.ce;
        const bool done = play_one(cur.path, pit, buf);
        const double endPos = (ps.outRate > 0 ? (double)ps.played.load() / (double)ps.outRate : 0.0);
        const size_t endPlayed = ps.played.load();
        std::string endErr = ps.error;
        const std::string endCur = cur.path;
        {
            std::ostringstream es;
            es << "END pos=" << endPos
               << " played=" << endPlayed << " total=" << ps.total.load()
               << " clip=" << g_dbgClip.load()
               << " error=\"" << endErr << "\""
               << " cue=" << (cur.isCue() ? cue_range_text(cur.cs, cur.ce) : std::string("-"))
               << " file=" << endCur
               << " v" << RLPLAYER_VERSION;
            play_log(es.str());
        }
        {
            std::lock_guard<std::mutex> lk(g_lastEndMx);
            g_lastEnd.isPosZeroNoErr = (endPos == 0.0 && endPlayed == 0 && endErr.empty());
            g_lastEnd.file = endCur;
            g_lastEnd.tp = std::chrono::steady_clock::now();
        }
        if (ps.stop.load() || !done) break;

        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            if (!queue_advance_locked(cur, idx, idx)) break;
        }
        queue_save();
    }
    ps.playing = false;
}

// ---- UPnP / DLNA 投放队列推进线程：监听当前投放曲自然播完并按 g_q.mode 自动推进下一曲 ----
static void upnp_queue_thread(PlayParams pInit, size_t startIdx) {
    struct ActiveGuard {
        ~ActiveGuard() { g_upnpQueueActive.store(false); }
    } guard;
    auto& ps = g_ps;
    size_t idx = startIdx;
    QItem cur;
    {
        std::lock_guard<std::mutex> lk(g_q.mtx);
        if (idx < g_q.items.size()) cur = g_q.items[idx];
        else cur = QItem(pInit.file, pInit.cueStart, pInit.cueEnd);
    }
    while (!ps.stop.load() && g_upnpPlayer.load()) {
        const auto st = rta::net::CastManager::instance().get_state();
        if (st.running) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        if (ps.stop.load() || !g_upnpPlayer.load()) return;
        if (!st.endedNaturally) {
            set_active_cast_dev("");
            if (!st.error.empty()) upnp_mark_player_state(cur.path, false, st.error, pInit.upnpDev);
            play_log("CAST_END natural=0 file=" + cur.path + " error=\"" + st.error + "\"");
            g_upnpQueueActive.store(false);
            g_upnpPlayer.store(false);
            ps.playing.store(false);
            ps.paused.store(false);
            return;
        }
        play_log("CAST_END natural=1 pos=" + std::to_string(st.positionSec) +
                 " dur=" + std::to_string(st.durationSec) + " file=" + cur.path);
        QItem nextItem;
        int modeNow = 0;
        bool hasNext = false;
        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            modeNow = g_q.mode;
            hasNext = queue_advance_locked(cur, idx, idx);
            if (hasNext && idx < g_q.items.size()) nextItem = g_q.items[idx];
            else hasNext = false;
        }
        if (!hasNext) {
            set_active_cast_dev("");
            play_log("CAST_QUEUE_DONE mode=" + std::to_string(modeNow));
            g_upnpQueueActive.store(false);
            g_upnpPlayer.store(false);
            ps.playing.store(false);
            ps.paused.store(false);
            return;
        }
        queue_save();
        if (nextItem.cs >= 0.0) {
            set_active_cast_dev("");
            const std::string cerr = "UPnP 投放不支持 CUE 分轨（渲染器只能播整个文件），请切到本地后端";
            upnp_mark_player_state(nextItem.path, false, cerr, pInit.upnpDev);
            play_log("CAST_AUTO_REJECT cue file=" + nextItem.path);
            g_upnpQueueActive.store(false);
            g_upnpPlayer.store(false);
            ps.playing.store(false);
            ps.paused.store(false);
            return;
        }
        if (ps.stop.load() || !g_upnpPlayer.load()) {
            set_active_cast_dev("");
            return;
        }
        PlayParams pNext = next_track_params(pInit);
        apply_dsp_settings_snapshot(pNext, params_snapshot());
        if (pNext.upnpDev.empty()) pNext.upnpDev = pInit.upnpDev;
        std::string err;
        const bool started = upnp_start_track(pNext, nextItem.path, err);
        if (ps.stop.load() || !g_upnpPlayer.load()) {
            if (started && !g_upnpPlayer.load()) {
                rta::net::CastManager::instance().stop();
                set_active_cast_dev("");
            }
            return;
        }
        if (!started) {
            set_active_cast_dev("");
            upnp_mark_player_state(nextItem.path, false, err, pNext.upnpDev);
            play_log("CAST_AUTO_FAIL index=" + std::to_string(idx) +
                     " file=" + nextItem.path + " error=\"" + err + "\"");
            g_upnpQueueActive.store(false);
            g_upnpPlayer.store(false);
            ps.playing.store(false);
            ps.paused.store(false);
            return;
        }
        cur = nextItem;
        upnp_note_started(cur.path, pNext.upnpDev);
        ps.outRate = 0;
        ps.outBits = 0;
        ps.played.store(0);
        ps.total.store(0);
        ps.paused.store(false);
        ps.playing.store(true);
        play_log("CAST_AUTO_NEXT mode=" + std::to_string(modeNow) +
                 " index=" + std::to_string(idx) + " file=" + cur.path);
    }
}

// ---------------- 播放中切换 EQ/IR 的热重载（2026-10-25「耳机 EQ 切了没变化」核心修复）----------------
// 为什么必须有这一步（用户原话「耳机 EQ 切换之后，感觉没什么变化」）：
//   EQ 链是在 play_one 开头**一次性**从 p.eqFile 建进 Pipeline 的，之后播放线程再也不会看它。
//   所以用户在设置页点「应用到 EQ」换预设时，正在播的这一首 100% 不会有任何变化 ——
//   这不是听感玄学，是代码里根本没有热更新路径。用户在「边听边对比」这个最自然的用法下，
//   得到的就是"切了没变化"。
//
// 修法：换 EQ = 换一条管线。停旧线程 → 用新 eqFile 从**同一位置**起重播。
//   * 位置用 frac（played/total）算，由 start_pos_for 同时定 pos 与 played，
//     进度条与声音不会互相矛盾；
//   * frac 太靠近开头/结尾（<0.5% / >99%）时直接从头播 —— 那种位置"从头"与"接着播"
//     听不出差别，反而不该为它多写一条路径。
// 返回 true = 真的重启了播放线程（调用方据此在 JSON 里回 hotReload）。
static bool eq_hot_reload(const PlayParams& pNew, double frac, const char* why) {
    auto& ps = g_ps;
    // 只有「本地播放中」才热重载：UPnP 投放由渲染器解码，本机管线根本没参与；
    // 没在播就什么都不用做（下次起播自然会读到新设置）。
    if (!ps.playing.load() || g_upnpPlayer.load()) return false;
    size_t curIdx = 0;
    bool haveItem = false;
    {
        std::lock_guard<std::mutex> lk(g_q.mtx);
        if (!g_q.items.empty()) {
            curIdx = (g_q.index < g_q.items.size()) ? g_q.index : 0;
            haveItem = true;
        }
    }
    if (!haveItem) return false;

    PlayParams p = pNew;
    const bool keepPos = (frac > 0.005 && frac < 0.99);
    p.initialSeekFrac = keepPos ? frac : -1.0;

    // 停旧管线（协作：置 stop 让 queue_thread 自己退，绝不 force-kill —— 铁律 2）
    ps.stopJoin();
    // 重启期间的瞬态必须是"可解释的"，否则前端会把这一刻读成"播完了/出错了"
    // ★ seekReq 同时承担两件事，缺一不可：
    //   ① 旧管线残留的跳转请求必须作废（-1），否则新管线一起来就先跳一次；
    //   ② 保留位置时**必须**再置一次 frac —— render_loop 内部的 played 是它自己的局部量
    //      （从 0 开始数，每次写设备就 ps.played.store(局部值)），不喂 seekReq 的话
    //      它会把刚设好的"从 50% 起"覆盖成"从 0 起" ⟹ 声音在 50%、进度条在 0%，自相矛盾。
    //      seekReq 的处理恰好就是 played = frac*totalOut + seekFrame = frac*inFrames，
    //      与 start_pos_for 同一口径（render_loop.h 在别的子代理手上，这里不去改它）。
    ps.seekReq.store(keepPos ? frac : -1.0);
    ps.pauseReq.store(false);
    ps.paused.store(false);
    ps.played.store(0);
    ps.total.store(0);
    ps.playing.store(true);
    {
        std::ostringstream es;
        es.setf(std::ios::fixed); es.precision(4);
        es << "EQ_RELOAD reason=" << (why ? why : "eq-changed")
           << " idx=" << curIdx
           << " frac=" << p.initialSeekFrac
           << " eq=" << (p.eqFile.empty() ? "(none)" : p.eqFile)
           << " ir=" << (p.convIr.empty() ? "(none)" : p.convIr);
        play_log(es.str());
    }
    ps.restart([p, curIdx] { return queue_thread(p, curIdx); });
    return true;
}

// ---------------- HTTP 处理 ----------------
static std::string page();

// F3：端点探活缓存。probe_formats 对 16/24/32 各跑一遍独占支持率（每端点最多约 1s），
// 而 webui 是单线程 accept —— /api/diag 每次实时探活会让期间的全部 API 排队。
// 这里按端点 id 缓存探活结果，TTL 60s；?refresh=1 强制重探。

// ---------------- DeepSeek API Key（2026-10-22 功能4）----------------
// 用户原话：「元数据没有提供 ds 的 api 输入接口（就默认 deepseek）」。
//
// 红线（本端点存在的唯一理由）：
//   * key 绝不进源码、绝不进安装包 —— 只落在 exe 同目录 rlplayer-llm.conf；
//   * 界面【只显示掩码】，GET 不返回明文；POST 只写不读；
//   * 写 conf 时保留既有行（proxy= / 注释）—— 走 llm_config_save_merge，
//     不是整文件重写的 llm_config_save；
//   * 测试连接的错误一律过 llm_redact，服务端把 key 回显进错误文本也不会漏。
//
// 存哪里：rlplayer-llm.conf 与 enrich 的 llm_config_load 是同一份文件，
// 所以「界面填的 key」就是「补全时用的 key」，不存在第二个真相源。
static std::string llm_conf_path() { return path_in_exe_dir("rlplayer-llm.conf"); }

// 只读状态：是否已配置 + 掩码 + 模型/端点 + 代理行是否在。绝不返回 api_key 明文。
static std::string llm_status_json() {
    const rta::meta::LlmConfig c = rta::meta::llm_config_load(llm_conf_path());
    std::ostringstream j;
    j << "{\"ok\":true"
      << ",\"configured\":" << (c.apiKey.empty() ? "false" : "true")
      << ",\"masked\":\"" << jesc(rta::meta::llm_mask_key(c.apiKey)) << "\""
      << ",\"model\":\"" << jesc(c.model) << "\""
      << ",\"baseUrl\":\"" << jesc(c.baseUrl) << "\""
      << ",\"path\":\"" << jesc(llm_conf_path()) << "\""
      << ",\"proxy\":" << (llm_conf_proxy_line().empty() ? "false" : "true")
      << ",\"monthlyCap\":" << c.monthlyCap
      << ",\"currentUsage\":" << rta::meta::llm_get_monthly_count(rta::meta::llm_current_month(), c.usagePath)
      // 1.1.4-beta4：联网检索端点状态（绝不回显明文 key，只给掩码 + provider + 自定义 base）。
      << ",\"searchProvider\":\"" << jesc(rta::meta::ds_provider_of(c)) << "\""
      << ",\"searchBaseUrl\":\"" << jesc(c.searchBaseUrl) << "\""
      << ",\"searchMasked\":\"" << jesc(rta::meta::llm_mask_key(c.searchKey)) << "\""
      << "}";
    return j.str();
}

// key/值合法性：长度上限 + 不允许控制字符与空格（粘进来的 key 常带换行/空格，
// 写进 conf 会把文件结构弄坏，读的时候又被 trim 掉，症状极难查）。
static bool llm_value_ok(const std::string& v, size_t maxLen) {
    if (v.size() > maxLen) return false;
    for (unsigned char c : v) {
        if (c < 0x20 || c == 0x7f) return false;
        if (c == ' ') return false;
    }
    return true;
}

// 「测试连接」：最小一次 chat 请求（max_tokens=8），只判「key 有效」。
// 单独用 15s 超时而不是 llm_chat 的 60s —— 这是交互按钮，不能让设置页转一分钟。
// 返回体只带模型/耗时/token 数：reply 内容对用户没用，反而多一个可能夹带信息的面。
static std::string llm_test_json() {
    const rta::meta::LlmConfig c = rta::meta::llm_config_load(llm_conf_path());
    if (c.apiKey.empty())
        return "{\"ok\":false,\"error\":\"尚未配置 API Key\"}";
    const std::string body = rta::meta::llm_build_chat_body(
        c.model, { rta::meta::LlmMessage{"user", "ping"} }, 8, 0.0f, false);
    const auto t0 = std::chrono::steady_clock::now();
    // 2026-11-07（1.1.4-beta3）：「测试连接」与 llm_chat 走同一套候选路径（base -> base/v1）。
    // 只在 404/405（这条路径不存在）时换下一条；401/429/5xx 一律照原样报出来。
    // 不这么做就会出现「模型清单拉得到、点测试连接却 404」的自相矛盾，用户会误判成 key 坏了。
    rta::net::HttpResponse resp;
    std::string usedPath;
    for (const std::string& cand : rta::meta::llm_base_candidates(c.baseUrl)) {
        const std::string url = cand + "/chat/completions";
        resp = rta::net::http_post(url, body,
            { "Authorization: Bearer " + c.apiKey }, "application/json", 15000);
        if (resp.status == 404 || resp.status == 405) continue;   // 路径不对 -> 试下一条候选
        const std::string base = rta::meta::llm_normalize_base(c.baseUrl);
        if (url.size() > base.size()) usedPath = url.substr(base.size());
        break;
    }
    const long long ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    const std::string text(resp.body.begin(), resp.body.end());
    if (resp.status == 0) {
        // 网络层失败（连不上 / 超时 / DNS）：这一句是**整句按语言选择**的，不是逐词替换。
        // 旧文案是 "网络请求失败: " + resp.error，而 resp.error 本身已经带「请求失败: 」
        // 前缀（src/platform/macos/http_posix.h:260）⟹ 用户看到
        // 「网络请求失败: 请求失败: Couldn't connect to server」。这里先用 cast_err 的
        // 前缀剥离去掉重复项，再套语言整句；底层原因（curl 英文文案 / 系统中文串）原样保留，
        // 绝不逐词翻译。llm_redact 仍是唯一出口，key 不会被带出去。
        const std::string detail = rta::net::cast_err::strip_dup_cn_prefix(resp.error);
        const std::string e = rta::meta::llm_redact(c.apiKey,
            ui_lang_en()
                ? (detail.empty() ? std::string("Network request failed")
                                  : ("Network request failed: " + detail))
                : (detail.empty() ? std::string("网络请求失败")
                                  : ("网络请求失败: " + detail)));
        return "{\"ok\":false,\"error\":\"" + jesc(e) + "\",\"latencyMs\":" + std::to_string(ms) + "}";
    }
    const rta::meta::LlmReply p = rta::meta::llm_parse_chat_response(text);
    if (resp.status < 200 || resp.status >= 300) {
        std::string detail = p.error;
        const std::string serverPrefix = "服务端错误: ";
        if (ui_lang_en() && detail.rfind(serverPrefix, 0) == 0)
            detail = "Server error: " + detail.substr(serverPrefix.size());
        const std::string e = rta::meta::llm_redact(c.apiKey,
            "HTTP " + std::to_string(resp.status) + (detail.empty() ? "" : ": " + detail));
        return "{\"ok\":false,\"error\":\"" + jesc(e) + "\",\"latencyMs\":" + std::to_string(ms) + "}";
    }
    if (!p.ok) {
        const std::string e = rta::meta::llm_redact(c.apiKey, p.error);
        return "{\"ok\":false,\"error\":\"" + jesc(e) + "\",\"latencyMs\":" + std::to_string(ms) + "}";
    }
    return "{\"ok\":true,\"model\":\"" + jesc(c.model) + "\",\"latencyMs\":" +
           std::to_string(ms) + ",\"tokens\":" + std::to_string(p.totalTokens) +
           ",\"path\":\"" + jesc(usedPath) + "\"}";
}

// 2026-10-27（用户 261027-06 P1）：GET /api/llm/models —— 拉取当前可用模型列表。
// 契约：
//   * 永远 HTTP 200：拉不到就 ok=false + error，界面保留手填输入框，绝不把设置页弄崩；
//   * models[] 只给 id(+ownedBy)，按服务端顺序；
//   * current = 配置里现在用的 model；currentInList = 它是否在列表里（false ⟹ 界面提示重选）；
//   * cached = 这次是否命中进程内 60 s 缓存；?refresh=1 强制重拉。
static std::string llm_models_json(const std::string& path) {
    const rta::meta::LlmConfig c = rta::meta::llm_config_load(llm_conf_path());
    const bool force = (path.find("refresh=1") != std::string::npos) ||
                       (path.find("force=1") != std::string::npos);
    bool cached = false;
    const rta::meta::LlmModelList ml = rta::meta::llm_models_fetch(c, 15000, force, &cached);

    std::ostringstream j;
    j << "{\"ok\":" << (ml.ok ? "true" : "false")
      << ",\"configured\":" << (c.apiKey.empty() ? "false" : "true")
      << ",\"current\":\"" << jesc(c.model) << "\""
      << ",\"baseUrl\":\"" << jesc(rta::meta::llm_base_url(c.baseUrl)) << "\""
      << ",\"cached\":" << (cached ? "true" : "false")
      << ",\"latencyMs\":" << ml.latencyMs
      << ",\"count\":" << ml.count()
      << ",\"currentInList\":" << (ml.ok && ml.has(c.model) ? "true" : "false")
      // 2026-11-07（1.1.4-beta3）：OpenAI 兼容端点有两种常见写法（带 /v1 与不带 /v1），
      // 命中哪一条要让用户看得见 —— 设置页据此提示「这台网关走的是 /v1/models」。
      << ",\"path\":\"" << jesc(ml.modelsPath) << "\""
      << ",\"resolvedBase\":\"" << jesc(ml.resolvedBase) << "\""
      << ",\"tried\":[";
    for (size_t i = 0; i < ml.triedPaths.size(); ++i) {
        if (i) j << ",";
        j << "\"" << jesc(ml.triedPaths[i]) << "\"";
    }
    j << "]";
    if (!ml.ok) j << ",\"error\":\"" << jesc(ml.error) << "\"";
    j << ",\"models\":[";
    for (size_t i = 0; i < ml.models.size(); ++i) {
        if (i) j << ",";
        j << "{\"id\":\"" << jesc(ml.models[i].id) << "\"";
        if (!ml.models[i].ownedBy.empty())
            j << ",\"ownedBy\":\"" << jesc(ml.models[i].ownedBy) << "\"";
        j << "}";
    }
    j << "]}";
    play_log(std::string("LLM_MODELS ") + (ml.ok ? "ok" : "failed") +
             " count=" + std::to_string(ml.count()) +
             " cached=" + (cached ? "1" : "0") +
             " latencyMs=" + std::to_string(ml.latencyMs) +
             " current=" + c.model +
             " inList=" + ((ml.ok && ml.has(c.model)) ? "1" : "0") +
             (ml.ok ? std::string() : (" err=" + ml.error)));
    return j.str();
}

// 简介返回 JSON 附带「实体种类 / 是否来自缓存」标志（2026-10-23 用户 261023-03 #2/#3）：
// 前端据此决定加载态与是否重复请求；summary_to_json 本体是缓存文件格式，不掺入运行时标志。
static std::string summary_json_with_flags(const rta::meta::SummaryResult& sr,
                                           const std::string& kind, bool cached,
                                           bool stale = false) {
    std::string js = rta::meta::summary_to_json(sr);
    const size_t close = js.find_last_of('}');
    if (close == std::string::npos) return js;
    // 2026-11-08（1.1.4-beta7 速度，stale-while-revalidate）：
    //   summaryStale=true 表示"这是过期的磁盘缓存，后台正在重新生成"（summaryCached 仍为 true，
    //   语义诚实：内容确实来自缓存）。旧前端不认这两个字段也能正常渲染，只是不会自动再拉一次。
    js.insert(close, ",\"summaryKind\":\"" + jesc(kind) + "\",\"summaryCached\":" +
                     (cached ? "true" : "false") + ",\"summaryAvailable\":true" +
                     (stale ? ",\"summaryStale\":true,\"summaryRefreshing\":true" : ""));
    return js;
}

// 1.1.5-beta2 M-13：track 响应可选附带 identity 对象（解析出的 title/artist/album/source）。
// extra 是已经拼好的 ",\"identity\":{...}" 前缀片段，插在 JSON 对象的最后一个 '}' 之前。
static std::string summary_with_extra(const std::string& body, const std::string& extra) {
    if (extra.empty()) return body;
    const size_t close = body.find_last_of('}');
    if (close == std::string::npos) return body;
    std::string out = body;
    out.insert(close, extra);
    return out;
}

// 2026-11-08（beta7 速度）：pending 响应带轮询建议（前端可据此把 2s 轮询降到 ~300ms，
// 平均少等 0~1.7s）。字段全部可选，旧前端忽略即可；retryAfterMs 钳在 200..1500。
static std::string summary_pending_json(const std::string& kind, long long elapsed_ms) {
    if (elapsed_ms < 0) elapsed_ms = 0;
    long long retry = 300;
    if (elapsed_ms > 8000) retry = 600;
    if (elapsed_ms > 20000) retry = 1000;
    if (retry < 200) retry = 200;
    if (retry > 1500) retry = 1500;
    return "{\"ok\":false,\"pending\":true,\"error\":\"正在整理资料\",\"summaryKind\":\"" + jesc(kind) +
           "\",\"summaryCached\":false,\"retryAfterMs\":" + std::to_string(retry) +
           ",\"elapsedMs\":" + std::to_string(elapsed_ms) + "}";
}


// 2026-11-08（1.1.4-beta8 性能）：/api/meta 的探测结果内存缓存。
// 实测（5867 首库、/Volumes/Music）：/api/meta p50 8.5ms、max 29ms —— probe_media 内部要
// 起 ffprobe 子进程，而 /api/meta 在每次切歌/页面重绘/打开单曲页时都会被前端调一次。
// 同一首歌在一次会话里反复被问，每次都 fork 一个 ffprobe 完全没必要。
// 缓存键 = 路径 + mtime + 文件大小：文件被写回/替换 ⟹ mtime/size 变 ⟹ 自动失效。
// 只缓存**纯探测结果**；MetaStore 的字段覆盖仍按原逻辑每次叠加（写回后文件 mtime 必变）。
struct MetaProbeMemoEntry {
    long long mtime = 0;
    long long size = 0;
    MediaInfo mi;
};
static std::mutex g_metaprobe_mu;
static std::map<std::string, MetaProbeMemoEntry> g_metaprobe;

static MediaInfo probe_media_memoized(const std::string& file) {
    long long mtime = 0, size = 0;
    bool statOk = false;
    {
        std::error_code ec;
        const fs::path p = fs::u8path(file);
        const auto mt = fs::last_write_time(p, ec);
        if (!ec) {
            const auto fsz = fs::file_size(p, ec);
            if (!ec) {
                mtime = (long long)std::chrono::duration_cast<std::chrono::seconds>(
                            mt.time_since_epoch()).count();
                size = (long long)fsz;
                statOk = true;
            }
        }
    }
    if (statOk) {
        std::lock_guard<std::mutex> lk(g_metaprobe_mu);
        auto it = g_metaprobe.find(file);
        if (it != g_metaprobe.end() && it->second.mtime == mtime && it->second.size == size)
            return it->second.mi;
    }
    MediaInfo mi = probe_media(file);
    if (statOk) {
        std::lock_guard<std::mutex> lk(g_metaprobe_mu);
        if (g_metaprobe.size() >= 512) g_metaprobe.clear();   // 简单上限：满了整批清（会话级缓存）
        g_metaprobe[file] = MetaProbeMemoEntry{mtime, size, mi};
    }
    return mi;
}

// ---------------------------------------------------------------------------
// 1.1.5-beta2 M-12：/api/entity/knowledge 后台 job
//
// 判据（PLAN §1.5）：handler 线程绝不做网络；命中 fresh v6 缓存同步秒回；
// 未命中起/复用后台 job（key=eid|lang），立即返回 pending；轮询到 done 一次性交付后移除。
// 退出安全沿用 BgJobGuard + g_shutdown + HttpCancellationScope 模式（见 summary_job_start_fn），
// 绝不 force-kill。JobRegistry 的 shutdown() 与 set_shutdown_flag 同处关闭新派发。
// ---------------------------------------------------------------------------
static std::string knowledge_json_from_result(const rta::meta::KnowledgeResult& kr,
                                              const std::string& entId,
                                              const std::string& kindTag,
                                              const std::string& name,
                                              bool pending) {
    const bool ok = !kr.materials.empty();
    std::ostringstream j;
    j << "{\"ok\":" << (ok ? "true" : "false")
      << ",\"pending\":" << (pending ? "true" : "false")
      << (pending ? ",\"knowledge\":true" : "")
      << ",\"entity\":{"
      << "\"id\":\"" << jesc(entId) << "\","
      << "\"kind\":\"" << jesc(kindTag) << "\","
      << "\"name\":\"" << jesc(name) << "\""
      << "},"
      << "\"materials\":[";
    for (size_t i = 0; i < kr.materials.size(); ++i) {
        if (i) j << ",";
        const auto& m = kr.materials[i];
        j << "{"
          << "\"source\":\"" << jesc(m.source) << "\","
          << "\"kind\":\"" << jesc(m.kind) << "\","
          << "\"subject\":\"" << jesc(m.subject) << "\","
          << "\"title\":\"" << jesc(m.title) << "\","
          << "\"text\":\"" << jesc(m.text) << "\","
          << "\"url\":\"" << jesc(m.url) << "\","
          << "\"lang\":\"" << jesc(m.lang) << "\","
          << "\"fetched_at\":" << m.fetched_at << ","
          << "\"expires_at\":" << m.expires_at << ","
          << "\"authority\":" << m.authority
          << "}";
    }
    j << "],\"errors\":[";
    bool firstErr = true;
    for (const auto& ep : kr.errors) {
        if (!firstErr) j << ",";
        firstErr = false;
        j << "{\"source\":\"" << jesc(ep.first) << "\",\"error\":\"" << jesc(ep.second) << "\"}";
    }
    if (!ok && !pending && kr.errors.empty()) {
        const std::string errText = !kr.error.empty() ? kr.error : "未找到任何相关权威材料";
        j << "{\"source\":\"general\",\"error\":\"" << jesc(errText) << "\"}";
    }
    j << "],"
      << "\"from_cache\":" << (kr.from_cache ? "true" : "false") << ","
      << "\"offline\":" << (kr.offline ? "true" : "false") << ","
      << "\"stale\":" << (kr.stale ? "true" : "false") << ","
      << "\"cache_ver\":" << kr.cache_ver
      << "}";
    return j.str();
}

// 后台线程：只调 knowledge_fetch（网络 + 原子写 v6 缓存），结果交给 JobRegistry。
static void knowledge_job_start_fn(const std::string& key, std::uint64_t generation,
                                   const std::string& label,
                                   const std::string& entId, const std::string& kindTag,
                                   const std::string& name,
                                   std::function<rta::meta::KnowledgeResult()> work) {
    auto guard = std::make_shared<BgJobGuard>();
    if (!guard->active()) {   // 退出已开始：拒绝派发，落一条 done 让轮询收尾（不假装成功）
        rta::meta::KnowledgeResult kr;
        kr.error = "系统退出，任务取消";
        g_knowledge_jobs.finish(key, generation,
            knowledge_json_from_result(kr, entId, kindTag, name, false));
        return;
    }
    std::thread([key, generation, label, entId, kindTag, name, work, guard,
                 rid = rta::diag::current_rid()]() {
        rta::diag::ScopedRid diagRid(rid);
        rta::net::HttpCancellationScope httpCancel(&g_shutdown);
        rta::meta::KnowledgeResult kr;
        kr.entityId = entId;
        try {
            kr = work();
            if (kr.entityId.empty()) kr.entityId = entId;
        } catch (const std::exception& e) {
            kr = rta::meta::KnowledgeResult();
            kr.entityId = entId;
            kr.error = std::string("资料拉取异常：") + e.what();
        } catch (...) {
            kr = rta::meta::KnowledgeResult();
            kr.entityId = entId;
            kr.error = "资料拉取未知异常";
        }
        // g_shutdown 置位后仍允许 finish（协作收尾）；BgJobGuard 析构保证 bg_job_end 归零，
        // stop_embedded 的有界等待能收干净。迟到结果由 key+generation 判定，JobRegistry 丢弃。
        (void)g_knowledge_jobs.finish(key, generation,
            knowledge_json_from_result(kr, entId, kindTag, name, false));
        (void)label;
    }).detach();
}

// ---------------- 资料简介后台生成（不阻塞单线程 HTTP accept）----------------
// 背景（2026-10-23 DEBUG 定位）：WebUi 是单线程阻塞 accept，/api/entity/summary 原先在 handler 里
// 同步跑 Wikipedia + Discogs + ds_search + LLM 综合，最坏可达数十秒；期间前端 400ms 一次的 /api/status
// 以及播放/暂停/音量/seek 全部排队 → 用户看到的是「整个界面卡死」。
// 现在：缓存命中仍然同步秒回；未命中则立即返回 {"pending":true} 并起后台线程，前端轮询同一 URL 取结果。
struct SummaryJob {
    bool running = false;
    bool done = false;
    bool ok = false;
    std::string body;
    long long started_at = 0;
    long long finished_at = 0;
};
static std::mutex g_summ_mu;
static std::map<std::string, SummaryJob> g_summ_jobs;

// 通用后台任务：work 里跑检索/综合，完成后把 JSON 放进 job 表，由前端轮询取走。
static void summary_job_start_fn(const std::string& key, const std::string& kindStr,
                                 const std::string& label,
                                 std::function<rta::meta::SummaryResult()> work) {
    auto guard = std::make_shared<BgJobGuard>();
    if (!guard->active()) return; // 退出已经开始，禁止再派发访问共享状态的线程。
    std::thread([key, kindStr, label, work, guard, rid=rta::diag::current_rid()]() {
        rta::diag::ScopedRid diagRid(rid);
        if (g_shutdown.load()) {
            std::lock_guard<std::mutex> lk(g_summ_mu);
            auto& job = g_summ_jobs[key];
            job.running = false;
            job.done = true;
            job.ok = false;
            job.body = "{\"ok\":false,\"error\":\"系统退出，任务取消\",\"summaryKind\":\"" + jesc(kindStr) + "\",\"summaryCached\":false}";
            job.finished_at = (long long)std::time(nullptr);
            return;
        }

        rta::net::HttpCancellationScope httpCancel(&g_shutdown);
        rta::meta::SummaryResult sr;
        try {
            sr = work();
        } catch (const std::exception& e) {
            sr.ok = false;
            sr.error = std::string("资料整理异常：") + e.what();
        } catch (...) {
            sr.ok = false;
            sr.error = "资料整理未知异常";
        }

        // work 结束后再次检查 cancel，如果退出中则避免后续阶段/写共享状态，但保证结束登记与清理
        if (g_shutdown.load()) {
            std::lock_guard<std::mutex> lk(g_summ_mu);
            auto& job = g_summ_jobs[key];
            job.running = false;
            job.done = true;
            job.ok = false;
            job.body = "{\"ok\":false,\"error\":\"系统退出，任务取消\",\"summaryKind\":\"" + jesc(kindStr) + "\",\"summaryCached\":false}";
            job.finished_at = (long long)std::time(nullptr);
            return;
        }

        std::string body;
        if (!sr.ok) {
            play_log("SUMMARY failed kind=" + kindStr + " name=" + label + " err=" + sr.error);
            body = "{\"ok\":false,\"error\":\"" + jesc(sr.error.empty() ? "资料整理失败" : sr.error) +
                   "\",\"summaryKind\":\"" + jesc(kindStr) + "\",\"summaryCached\":false}";
        } else {
            play_log("SUMMARY generated kind=" + kindStr + " name=" + label + " eid=" + key +
                     " fromCache=" + std::string(sr.from_cache ? "1" : "0") +
                     " unverified=" + std::string(sr.unverified ? "1" : "0") +
                     // 2026-10-24（261024-02 #1/#7）：分阶段耗时（search/fetch/llm），用于回答"为什么慢"
                     (sr.diag.empty() ? std::string() : (" diag=" + sr.diag)));
            body = summary_json_with_flags(sr, kindStr, sr.from_cache);
        }
        {
            std::lock_guard<std::mutex> lk(g_summ_mu);
            auto& job = g_summ_jobs[key];
            job.running = false;
            job.done = true;
            job.ok = sr.ok;
            job.body = body;
            job.finished_at = (long long)std::time(nullptr);
        }   // 锁必须先放，再由 BgJobGuard 析构触发 bg_job_end()（顺序完全确定）
    }).detach();
}

static void summary_job_start(const std::string& key, rta::meta::EntityKind ek, const std::string& name,
                              const std::string& lang, const std::string& kindStr,
                              const rta::meta::RetrievalOptions& ropts) {
    summary_job_start_fn(key, kindStr, name, [ek, name, lang, ropts]() {
        return rta::meta::retrieval_fetch(ek, name, lang, ropts);
    });
}

// ---------------------------------------------------------------------------
// 副作用端点必须 POST（2026-10-25，外部评审 P1#6）
//
// 背景（实测，build-dbg-net http_probe）：
//   GET /api/fav?file=...&on=1      → 200，并且真的写进 rlplayer-favs.json
//   GET /api/pl/save?name=x         → 建 playlists\x.m3u8
//   GET /api/lib/remove?path=<dir>  → 200，剔除记录并落盘
//   GET /api/lib/scan / prune / quit / play / settings …
// 全部可被一个 <img src="http://127.0.0.1:8899/api/lib/remove?path=D:\Music"> 触发 ——
// 因为 handler 从不看 method，而 WebUi 单线程 accept 对所有响应都回 200。
//
// 最小修法（不动前端：前端本来就一律用 fetch POST 调这些端点，见 ui_script.h 的 api()）：
//   ① 这张表里的端点只接受 POST（GET 一律 405 + JSON）；
//   ② 主页面 / 静态资源仍然是 GET。
// 只读端点（status/albums/diag/…）不受影响。
// ---------------------------------------------------------------------------
static bool is_side_effect_path(const std::string& p) {
    static const char* kNeedPost[] = {
        "/api/play", "/api/pause", "/api/stop", "/api/seek", "/api/loop", "/api/skip", "/api/volume",
        "/api/clear", "/api/repeat", "/api/shuffle", "/api/add", "/api/qdel", "/api/qmove",
        "/api/qorder", "/api/qsort", "/api/queue/set", "/api/sq",
        "/api/fav", "/api/pl", "/api/lib/scan", "/api/lib/prune", "/api/lib/remove",
        "/api/lib/roots", "/api/rescan", "/api/quit", "/api/shutdown", "/api/settings",
        "/api/writeback", "/api/enrich", "/api/peq", "/api/opra/apply", "/api/cast/start",
        "/api/cast/stop", "/api/upnp", "/api/src", "/api/input/start", "/api/input/stop",
        "/api/buffer/reset", "/api/upload",
        // CPU-intensive analysis must not be triggered by an incidental GET.
        "/api/compare",
        // Room measurement plays an audible sweep: a stray GET must never start it.
        "/api/roomcorr/measure", "/api/roomcorr/cancel",
        // U4：/api/miccal 的导入/清除会改进程内校准状态，必须 POST；GET 只做状态查询
        // （唯一放行点在 getReadOnlyOk，带 clear/path 参数的 GET 仍然 405）。
        "/api/miccal",
        // U16：/api/profiles 的 save/apply/delete 会写配置档并改设置；GET 只做无参列表查询
        // （唯一放行点在 getReadOnlyOk，带任何 query 的 GET 一律 405）。
        "/api/profiles",
        // 预设的 apply 会写 rlplayer-settings.conf（副作用）；caps 是只读查询，不进这张表
        "/api/preset/apply",
        // 专辑封面预热（2026-10-26）：会落盘 covercache + 打网络。
        // 只读端点是 /api/lib/cover（单张）与 /api/lib/cover/progress（进度）。
        "/api/lib/cover/prefetch", "/api/lib/cover/set",
        // v3.3.11：单曲封面手动设置 / 恢复自动（落盘 covercache，必须 POST）
        "/api/cover/set", "/api/cover/reset",
        // 1.1.4-beta10 页面内自检：会把结果落盘（副作用），必须 POST
        "/api/selftest/report", "/api/selftest/request",
        // 1.1.7.90 歌词 AI：会打网络并落盘 lyrics-cache（副作用），必须 POST
        "/api/lyrics/ai",
    };
    for (const char* k : kNeedPost) {
        const size_t n = std::strlen(k);
        if (p.compare(0, n, k) != 0) continue;
        // 前缀必须"整段"命中：/api/pause 不能匹配到 /api/pauses
        if (p.size() == n) return true;
        const char c = p[n];
        if (c == '/' || c == '?' || c == '&') return true;
    }
    return false;
}

// 只读白名单里的例外：这些端点在**同名前缀**下是查询语义，必须继续允许 GET。
// （/api/fav/list、/api/peq 的 GET 现状、/api/writeback 的 GET 预览、/api/settings 的 GET 读取）
static bool is_side_effect_exempt(const std::string& p) {
    static const char* kGetOk[] = {
        "/api/fav/list", "/api/pl/load", "/api/sq/list", "/api/sq/info", "/api/writeback/status", "/api/writeback/dry", "/api/src/browse",
        "/api/src/search", "/api/src/cover", "/api/lib/status", "/api/lib/stats",
        "/api/lib/albums", "/api/lib/album", "/api/lib/search", "/api/lib/cover",
        // /api/llm：GET = 读配置状态（已配置 + 掩码），POST = 保存；状态读取必须允许 GET。
        "/api/llm", "/api/llm/test",
    };
    // ★ 例外中的例外（2026-10-26）：白名单是按**前缀**放的，而 "/api/lib/cover" 下面还有
    //   /api/lib/cover/prefetch —— 它会落盘 covercache 并打网络，绝不能因为前缀相同而放行 GET。
    //   （一个 <img src=.../api/lib/cover/prefetch> 就能让整库去联网，正是这张表当年要防的事。）
    //   这条是 B-6 记录的同类缺陷：新增 /api/x 时必须检查是否已存在 /api/x 的兄弟端点。
    if (p.rfind("/api/lib/cover/prefetch", 0) == 0) return false;
    if (p.rfind("/api/lib/cover/set", 0) == 0) return false;
    // v3.3.11：/api/cover/set|reset 会落盘 covercache —— 前缀 /api/cover 本身是只读读图，
    // 必须把这两个子路径排除，否则一个 <img src> 就能改用户封面。
    if (p.rfind("/api/cover/set", 0) == 0) return false;
    if (p.rfind("/api/cover/reset", 0) == 0) return false;
    for (const char* k : kGetOk) if (p.rfind(k, 0) == 0) return true;
    return false;
}

// ---------------- 诊断现场快照（D4，2026-10-29）----------------
// 为什么必须只有**一份**：修前 /api/diag 与 /api/diagzip 各拼一份"现场"，
// 字段/口径已经漂移（zip 里的 diag.json 没有 endpoints、没有 lastError）。
// 诊断包与界面必须是同一份证据，否则用户说"包里看不到界面上的错误"，
// 而我们只能猜是哪个端口丢的。这里统一成一个纯函数：两边都调它，不递归 HTTP。
//
// 依赖 D6：运行标记/上次退出结论由 src/diag（基础代理）提供；未就绪时**如实写 unknown**
// 并给出缺失证据项，绝不用"看起来正常"顶替（铁律 4）。
static std::string diag_case_id() {
    static const std::string id = [] {
        const std::time_t t = std::time(nullptr);
        std::tm tmv{};
        localtime_r(&t, &tmv);
        char b[64];
        std::strftime(b, sizeof(b), "RLP-%Y%m%d-%H%M%S", &tmv);
        char p[32];
        std::snprintf(p, sizeof(p), "-%08lx", (unsigned long)current_pid());
        return std::string(b) + p;
    }();
    return id;
}
static std::string diag_sid() { return rta::diag::event_log().sid(); }
static rta::diag::EventLog& diag_ui_log() { static rta::diag::EventLog log; return log; }

// ---------------- 更新/反馈通道真实可达性探活（只读、不写日志、不发反馈、不下载包）----------------
using DiagChannelsTransport = std::function<rta::platform::HttpResult(const rta::platform::HttpRequest&)>;
static std::mutex& diag_channels_transport_mtx() {
    static std::mutex m;
    return m;
}
static DiagChannelsTransport& diag_channels_transport_slot() {
    static DiagChannelsTransport fn;
    return fn;
}
[[maybe_unused]] static void set_diag_channels_transport_for_test(DiagChannelsTransport fn) {
    std::lock_guard<std::mutex> lk(diag_channels_transport_mtx());
    diag_channels_transport_slot() = std::move(fn);
}

static std::mutex& diag_channels_cache_mtx() {
    static std::mutex m;
    return m;
}
static std::string& diag_channels_cache_slot() {
    static std::string s;
    return s;
}
static std::string diag_channels_cached_json() {
    std::lock_guard<std::mutex> lk(diag_channels_cache_mtx());
    return diag_channels_cache_slot();
}
[[maybe_unused]] static void clear_diag_channels_cache_for_test() {
    std::lock_guard<std::mutex> lk(diag_channels_cache_mtx());
    diag_channels_cache_slot().clear();
}

struct DiagChannelCheck {
    std::string channel;
    std::string url;
    bool ok = false;
    int http = 0;
    long long latency = 0;
    bool timedOut = false;
    std::string error;
};

static rta::update::UpdateChannel diag_current_update_channel() {
    // update.conf 与 mac_update 一样位于 config_dir（不是 state dir）；
    // state dir 只作为极端回退，避免诊断页报的通道与实际检查通道不一致。
    std::string dir = rta::platform::config_dir_utf8();
    if (dir.empty()) {
        if (const char* env = std::getenv("RLPLAYER_STATE_DIR")) {
            if (*env) {
                dir = env;
                while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/')) dir.pop_back();
            }
        }
    }
    if (dir.empty()) dir = runtime_state_dir();
    if (dir.empty()) return rta::update::kDefaultChannel;
    const std::string path = rta::platform::join(dir, "update.conf");
    if (path.empty()) return rta::update::kDefaultChannel;
    std::ifstream f(path, std::ios::binary);
    if (!f) return rta::update::kDefaultChannel;
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return rta::update::parse_update_config(text).channel;
}

static DiagChannelCheck diag_probe_channel_get(const std::string& url,
                                               const std::string& channel,
                                               bool isFeedback,
                                               const DiagChannelsTransport& transport) {
    DiagChannelCheck out;
    out.channel = channel;
    out.url = url;
    rta::platform::HttpRequest req;
    req.method = "GET";
    req.url = url;
    req.timeoutMs = 4000;
    req.proxy = rta::net::http_proxy();
    req.cancel = rta::net::http_detail::current_cancellation_token();
    const auto t0 = std::chrono::steady_clock::now();
    // 直接走 platform::http_request（或测试注入），不走 traced_request 以免写入 http.end 诊断日志。
    const rta::platform::HttpResult res = transport ? transport(req) : rta::platform::http_request(req);
    out.latency = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    if (out.latency < 0) out.latency = 0;
    out.http = res.status;
    out.timedOut = res.timedOut;

    if (res.timedOut) {
        out.ok = false;
        out.error = res.error.empty() ? "timeout (>4000ms)" : res.error;
    } else if (res.status >= 200 && res.status < 300) {
        out.ok = true;
        if (isFeedback && !res.body.empty()) {
            const std::string bodyStr(res.body.begin(), res.body.end());
            const auto j = rta::net::json_parse(bodyStr);
            if (j.type == rta::net::Json::Obj &&
                j["ok"].type == rta::net::Json::Bool && !j["ok"].b) {
                out.ok = false;
                std::string serr = j["error"].s();
                if (serr.size() > 160) serr.resize(160);
                out.error = serr.empty() ? "watchdog reported ok=false" : serr;
            }
        }
    } else {
        out.ok = false;
        if (!res.error.empty()) {
            out.error = res.error;
        } else if (res.status > 0) {
            out.error = "HTTP " + std::to_string(res.status);
        } else {
            out.error = "connection failed";
        }
    }
    if (!out.error.empty()) {
        out.error = rta::feedback::redact(rta::diag::redact_text(utf8_sanitize(out.error), nullptr, false));
    }
    return out;
}

static std::string diag_channels_probe_json() {
    DiagChannelsTransport transport;
    {
        std::lock_guard<std::mutex> lk(diag_channels_transport_mtx());
        transport = diag_channels_transport_slot();
    }
    const auto ch = diag_current_update_channel();
    const std::string chCode = rta::update::channel_config_value(ch);
    const std::string updUrl = rta::update::channel_manifest_url(ch, rta::update::kDefaultManifestUrl);
    const std::string fbUrl = rta::feedback::kFeedbackWatchdogUrl;

    const DiagChannelCheck upd = diag_probe_channel_get(updUrl, chCode, false, transport);
    const DiagChannelCheck fb  = diag_probe_channel_get(fbUrl, "", true, transport);
    const std::string checkedAt = rta::diag::iso8601_utc(std::time(nullptr));

    auto appendOne = [](std::ostringstream& s, const DiagChannelCheck& c, bool includeChannel) {
        s << "{";
        if (includeChannel) s << "\"channel\":\"" << jesc(c.channel) << "\",";
        s << "\"url\":\"" << jesc(c.url) << "\""
          << ",\"ok\":" << (c.ok ? "true" : "false")
          << ",\"http\":" << c.http
          << ",\"latency\":" << c.latency
          << ",\"timedOut\":" << (c.timedOut ? "true" : "false")
          << ",\"error\":\"" << jesc(c.error) << "\""
          << "}";
    };

    std::ostringstream j;
    j << "{\"ok\":true"
      << ",\"checkedAt\":\"" << jesc(checkedAt) << "\""
      << ",\"update\":";
    appendOne(j, upd, true);
    j << ",\"feedback\":";
    appendOne(j, fb, false);
    j << "}";
    const std::string out = j.str();
    {
        std::lock_guard<std::mutex> lk(diag_channels_cache_mtx());
        diag_channels_cache_slot() = out;
    }
    return out;
}

static std::string diag_basename(std::string s) {
    if (s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0) {
        const size_t q = s.find_first_of("?#");
        if (q != std::string::npos) s.resize(q);
    }
    while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    if (s.empty()) return std::string();
    const size_t sep = s.find_last_of("/\\");
    if (sep != std::string::npos) s = s.substr(sep + 1);
    return rta::diag::redact_text(utf8_sanitize(std::move(s)), nullptr, false);
}

static std::string diag_dir_leaf(std::string s) {
    while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    if (s.empty()) return std::string();
    s = rta::diag::redact_text(utf8_sanitize(std::move(s)), nullptr, false);
    while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    const size_t sep = s.find_last_of("/\\");
    if (sep != std::string::npos) s = s.substr(sep + 1);
    return rta::diag::redact_text(utf8_sanitize(std::move(s)), nullptr, false);
}

static std::string diag_url_host(std::string url) {
    const size_t sc = url.find("://");
    std::string rest = (sc != std::string::npos) ? url.substr(sc + 3) : url;
    const size_t pathPos = rest.find_first_of("/?#");
    if (pathPos != std::string::npos) rest.resize(pathPos);
    const size_t at = rest.rfind('@');
    if (at != std::string::npos) rest = rest.substr(at + 1);
    if (!rest.empty() && rest.front() == '[') {
        const size_t rb = rest.find(']');
        if (rb != std::string::npos) {
            return rta::diag::redact_text(utf8_sanitize(rest.substr(0, rb + 1)), nullptr, false);
        }
    }
    const size_t colon = rest.find(':');
    if (colon != std::string::npos) rest.resize(colon);
    return rta::diag::redact_text(utf8_sanitize(std::move(rest)), nullptr, false);
}

static std::string diag_app_bundle_id() {
    std::string id;
#if defined(__APPLE__)
    if (CFBundleRef b = ::CFBundleGetMainBundle()) {
        if (CFStringRef bid = ::CFBundleGetIdentifier(b)) id = mac_cfstr(bid);
    }
#endif
    if (id.empty()) id = "com.rta.rlplayer";
    return rta::diag::redact_text(utf8_sanitize(std::move(id)), nullptr, false);
}

static std::string diag_app_path_basename() {
    std::string raw;
#if defined(__APPLE__)
    uint32_t sz = 0;
    ::_NSGetExecutablePath(nullptr, &sz);
    if (sz > 0) {
        std::string buf(sz, '\0');
        if (::_NSGetExecutablePath(buf.data(), &sz) == 0) {
            buf.resize(std::strlen(buf.c_str()));
            raw = std::move(buf);
        }
    }
#endif
    if (!raw.empty()) {
        const size_t cm = raw.rfind("/Contents/MacOS/");
        if (cm != std::string::npos) {
            const std::string appLeaf = diag_dir_leaf(raw.substr(0, cm));
            if (!appLeaf.empty()) return appLeaf;
        }
        const std::string exeLeaf = diag_basename(raw);
        if (!exeLeaf.empty()) return exeLeaf;
    }
    return "RLPlayer";
}

static std::string diag_snapshot_json(bool withProbe) {
    auto& ps = g_ps;
    std::ostringstream j;
    // 2026-10-25：forceProbe 是 Windows 侧"强制重探"的开关；macOS 侧 caps() 每次都实查
    // （无缓存层），所以这里不再需要该变量。保留 refresh=1 的路由语义不变。
    const auto upSec = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - g_startTp).count();
    const std::string caseId = diag_case_id();
    const std::string sid = diag_sid();
    const unsigned long pidVal = current_pid();
    const std::string appBundleId = diag_app_bundle_id();
    const std::string appPathLeaf = diag_app_path_basename();

    std::string cfgDirRaw = rta::platform::config_dir_utf8();
    if (cfgDirRaw.empty()) cfgDirRaw = rta::platform::module_dir_utf8();
    std::string libDirRaw;
    if (const char* envLib = std::getenv("RLPLAYER_LIBRARY_DIR")) {
        if (*envLib) libDirRaw = envLib;
    }
    if (libDirRaw.empty()) libDirRaw = cfgDirRaw;
    const std::string stateDirLeaf = diag_dir_leaf(runtime_state_dir());
    const std::string libDirLeaf = diag_dir_leaf(libDirRaw);
    const std::string cfgDirLeaf = diag_dir_leaf(cfgDirRaw);

    std::string updText;
    if (!cfgDirRaw.empty()) {
        std::string sepDir = cfgDirRaw;
        while (!sepDir.empty() && (sepDir.back() == '/' || sepDir.back() == '\\')) sepDir.pop_back();
        std::ifstream uf(sepDir + "/update.conf", std::ios::binary);
        if (uf) updText.assign(std::istreambuf_iterator<char>(uf), std::istreambuf_iterator<char>());
    }
    const auto updCfg = rta::update::parse_update_config(updText);
    const std::string updChannel = rta::update::channel_config_value(updCfg.channel);
    const std::string updManifestHost = diag_url_host(rta::update::channel_manifest_url(updCfg.channel, updCfg.manifestUrl));
    const std::string fbEndpointHost = diag_url_host(rta::feedback::kFeedbackUploadUrl);
    const std::string fbWatchdogHost = diag_url_host(rta::feedback::kFeedbackWatchdogUrl);

    const rta::net::CastState castSt = rta::net::CastManager::instance().get_state();
    bool pbPlaying = false;
    bool pbPaused = false;
    std::string pbCurrent;
    std::string pbError;
    std::string psSignal;
    std::string topError;
    {
        std::lock_guard<std::mutex> lock(ps.mtx);
        const bool castMode = castSt.running || (g_upnpPlayer.load() && g_upnpQueueActive.load());
        const bool castFailed = (castSt.phase == "error" && !castSt.error.empty());
        const bool isCastPlaying = (castSt.phase == "playing" || castSt.phase == "serving");
        const bool isCastPreparing = (castSt.phase == "connecting" || castSt.phase == "decoding" || castSt.phase == "discovering");
        pbPlaying = castMode ? (isCastPlaying || isCastPreparing) : ps.playing.load();
        pbPaused = castMode ? (castSt.paused || castSt.transportState == "PAUSED" || castSt.transportState == "PAUSED_PLAYBACK") : ps.paused.load();
        pbCurrent = castMode
            ? (!castSt.sourceFile.empty() ? castSt.sourceFile : ps.current)
            : ((castFailed && !castSt.sourceFile.empty()) ? castSt.sourceFile : ps.current);
        topError = ps.error;
        pbError = castMode
            ? (!castSt.error.empty() ? castSt.error : ps.error)
            : (castFailed ? castSt.error : ps.error);
        psSignal = ps.signal;
    }
    size_t pbQueueCount = 0;
    {
        std::lock_guard<std::mutex> qlk(g_q.mtx);
        pbQueueCount = g_q.items.size();
    }
    const std::string pbCurrentLeaf = pbCurrent.empty() ? std::string() : diag_basename(pbCurrent);
    const std::string pbErrorSafe = rta::diag::redact_text(err_text_redacted(utf8_sanitize(pbError)), nullptr, false);
    const std::string topErrorSafe = rta::diag::redact_text(err_text_redacted(utf8_sanitize(topError)), nullptr, false);

    j << "{\"ok\":true"
      << ",\"version\":\"" << RLPLAYER_VERSION << "\""
      << ",\"build\":\"" << jesc(g_buildTime) << "\""
      << ",\"pid\":" << pidVal
      << ",\"uptime\":" << (long long)upSec
      << ",\"os\":\"" << jesc(rta::diag::os_version_string()) << "\""
      << ",\"cpu\":\"" << jesc(rta::diag::cpu_brand()) << "\""
      << ",\"gpu\":\"" << jesc(std::string(rta::dsp::GpuBridge::instance().available() ? "可用" : "不可用") +
                               std::string("(") + rta::dsp::GpuBridge::instance().status() + ")") << "\""
      << ",\"tester\":\"" << jesc(rta::diag::read_tester()) << "\""
      // case_id / sid：诊断包的关联键（前后端同码、同一个请求 id 的锚点）
      << ",\"caseId\":\"" << jesc(caseId) << "\""
      << ",\"sid\":\"" << jesc(sid) << "\""
      << ",\"rid\":\"" << jesc(rid_current()) << "\""
      << ",\"case_id\":\"" << jesc(caseId) << "\""
      << ",\"runState\":{\"lastExit\":\"" << rta::diag::run_marker().previous().reason_class()
      << "\",\"evidence\":\"" << jesc(rta::diag::run_marker().previous().zh_summary()) << "\"}"
      << ",\"errorCodeTable\":{\"version\":" << rta::diag::kErrorCodeTableVersion << "}"
      << ",\"port\":" << g_uiPort
      << ",\"lan\":" << (g_lanOn ? "true" : "false")
      << ",\"app\":{\"bundleId\":\"" << jesc(appBundleId)
      << "\",\"path\":\"" << jesc(appPathLeaf)
      << "\",\"build\":\"" << jesc(g_buildTime)
      << "\",\"version\":\"" << RLPLAYER_VERSION << "\"}"
      << ",\"runtime\":{\"stateDir\":\"" << jesc(stateDirLeaf)
      << "\",\"libraryDir\":\"" << jesc(libDirLeaf)
      << "\",\"configDir\":\"" << jesc(cfgDirLeaf)
      << "\",\"pid\":" << pidVal
      << ",\"port\":" << g_uiPort
      << ",\"lan\":" << (g_lanOn ? "true" : "false") << "}"
      << ",\"channels\":{\"updateChannel\":\"" << jesc(updChannel)
      << "\",\"updateManifestHost\":\"" << jesc(updManifestHost)
      << "\",\"feedbackEndpointHost\":\"" << jesc(fbEndpointHost)
      << "\",\"feedbackWatchdogHost\":\"" << jesc(fbWatchdogHost) << "\""
      << ",\"probe\":" << (diag_channels_cached_json().empty() ? "null" : diag_channels_cached_json())
      << "}"
      << ",\"playback\":{\"currentPath\":\"" << jesc(pbCurrentLeaf)
      << "\",\"playing\":" << (pbPlaying ? "true" : "false")
      << ",\"paused\":" << (pbPaused ? "true" : "false")
      << ",\"queueCount\":" << pbQueueCount
      << ",\"lastError\":\"" << jesc(pbErrorSafe) << "\"}";

    // 端点：每端点给友好名/ID/活状态 + 各档支持率（macOS caps() 无按位深分档，三档同表）。
    long long probeAgeMax = -1;
    j << ",\"probe\":{\"performed\":" << (withProbe ? "true" : "false")
      << ",\"skippedReason\":\"" << (withProbe ? "" : "调用方未请求探活") << "\"}";
    j << ",\"endpoints\":[";
    if (withProbe) {
        std::vector<MacDevInfo> devs;
        for (const auto& d : mac_enum_devices())
            if (d.hasOutput) devs.push_back(d);
        auto joinRates = [](const std::vector<uint32_t>& v) {
            std::string s;
            for (size_t k = 0; k < v.size(); ++k) { if (k) s += "/"; s += std::to_string(v[k]); }
            return s;
        };
        bool firstE = true;
        for (const auto& d : devs) {
            if (!firstE) j << ",";
            firstE = false;
            j << "{\"name\":\"" << jesc(d.name) << "\",\"id\":\"" << jesc(d.id) << "\""
              << ",\"default\":" << (d.isDefault ? "true" : "false")
              << ",\"transport_type\":" << d.transportType;
            auto out = rta::platform::create_audio_output();
            const rta::platform::DeviceCaps c = out ? out->caps(d.id) : rta::platform::DeviceCaps{};
            j << ",\"alive\":" << (c.rates.empty() ? "false" : "true")
              << ",\"r16\":" << c.rates.size()
              << ",\"r24\":" << c.rates.size()
              << ",\"r32\":" << c.rates.size()
              << ",\"rates16\":\"" << joinRates(c.rates) << "\""
              << ",\"rates24\":\"" << joinRates(c.rates) << "\""
              << ",\"rates32\":\"" << joinRates(c.rates) << "\"}";
        }
    }
    j << "],\"probeAge\":" << probeAgeMax;
    // 设置摘要：保留原有六键，补充非敏感运行参数白名单（绝不回显 ir/eq 等文件路径）
    {
        std::ifstream f(path_in_exe_dir("rlplayer-settings.conf"));
        std::map<std::string, std::string> rawCfg;
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t e = line.find('=');
            if (e == std::string::npos) continue;
            rawCfg[line.substr(0, e)] = line.substr(e + 1);
        }
        auto pickSafe = [&](const char* key, const char* defVal = "") {
            const auto it = rawCfg.find(key);
            std::string v = (it != rawCfg.end()) ? it->second : std::string(defVal ? defVal : "");
            return rta::diag::redact_text(utf8_sanitize(std::move(v)), nullptr, false);
        };
        const std::string backendVal = pickSafe("backend", "coreaudio");
        std::string outputVal = pickSafe("output", "");
        if (outputVal.empty()) outputVal = backendVal.empty() ? std::string("coreaudio") : backendVal;
        std::string rgModeVal = pickSafe("rg.mode", "");
        if (rgModeVal.empty()) rgModeVal = pickSafe("rg_mode", "");
        if (rgModeVal.empty()) rgModeVal = pickSafe("rgmode", "");
        if (rgModeVal.empty()) rgModeVal = pickSafe("rg", "");

        j << ",\"settings\":{\"backend\":\"" << jesc(backendVal)
          << "\",\"rate\":\"" << jesc(pickSafe("rate"))
          << "\",\"bits\":\"" << jesc(pickSafe("bits"))
          << "\",\"filter\":\"" << jesc(pickSafe("filter"))
          << "\",\"shaper\":\"" << jesc(pickSafe("shaper"))
          << "\",\"metaon\":\"" << jesc(pickSafe("metaon", "1"))
          << "\",\"channels\":\"" << jesc(pickSafe("channels"))
          << "\",\"device\":\"" << jesc(pickSafe("device"))
          << "\",\"output\":\"" << jesc(outputVal)
          << "\",\"buffer\":\"" << jesc(pickSafe("buffer"))
          << "\",\"hogexcl\":\"" << jesc(pickSafe("hogexcl"))
          << "\",\"rateFamilyPolicy\":\"" << jesc(pickSafe("rateFamilyPolicy"))
          << "\",\"filterNx\":\"" << jesc(pickSafe("filterNx"))
          << "\",\"sdmfilt\":\"" << jesc(pickSafe("sdmfilt"))
          << "\",\"sdmfiltnx\":\"" << jesc(pickSafe("sdmfiltnx"))
          << "\",\"phase\":\"" << jesc(pickSafe("phase"))
          << "\",\"taps\":\"" << jesc(pickSafe("taps"))
          << "\",\"twostage\":\"" << jesc(pickSafe("twostage"))
          << "\",\"isp\":\"" << jesc(pickSafe("isp"))
          << "\",\"dsd\":\"" << jesc(pickSafe("dsd"))
          << "\",\"dsdnative\":\"" << jesc(pickSafe("dsdnative"))
          << "\",\"directsdm\":\"" << jesc(pickSafe("directsdm"))
          << "\",\"modfamily\":\"" << jesc(pickSafe("modfamily"))
          << "\",\"modorder\":\"" << jesc(pickSafe("modorder"))
          << "\",\"streamdecode\":\"" << jesc(pickSafe("streamdecode"))
          << "\",\"gpuvendor\":\"" << jesc(pickSafe("gpuvendor"))
          << "\",\"irgpu\":\"" << jesc(pickSafe("irgpu"))
          << "\",\"uimode\":\"" << jesc(pickSafe("uimode"))
          << "\",\"lang\":\"" << jesc(pickSafe("lang"))
          << "\",\"rgMode\":\"" << jesc(rgModeVal) << "\"}";
    }
    // 日志尾 ≤8KB。当前日志不写 key 等敏感串；仍加一层 sk-[A-Za-z0-9]+ 掩码作保险
    {
        std::string tail;
        {
            std::ifstream f(path_in_exe_dir("rlplayer-playback.log"), std::ios::binary);
            if (f) {
                f.seekg(0, std::ios::end);
                const std::streamoff len = f.tellg();
                if (len > 0) {
                    f.seekg(len > 8192 ? len - 8192 : (std::streamoff)0);
                    tail.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
                }
            }
        }
        tail = rta::diag::redact_text(utf8_sanitize(tail), nullptr, false);
        j << ",\"logTail\":\"" << jesc(tail) << "\"";
    }
    // 最近事件（D1/D2 落盘后才有内容；没有就明确写 present:false 而不是空数组谎称"无异常"）
    size_t recentEvCount = 0;
    {
        const auto recent = rta::diag::event_log().recent(20);
        recentEvCount = recent.size();
        j << ",\"events\":{\"file\":\"events.jsonl\",\"present\":" << (rta::diag::event_log().is_open() ? "true" : "false")
          << ",\"recentCount\":" << recent.size() << ",\"recent\":[";
        for (size_t i = 0; i < recent.size(); ++i) { if (i) j << ","; j << rta::diag::event_to_json(recent[i]); }
        j << "]}";
    }
    {
        const auto evStats = rta::diag::event_log().stats();
        const auto uiStats = diag_ui_log().stats();
        const auto evCfg = rta::diag::event_log().config();
        const int retFiles = std::max(1, evCfg.files);
        const uint64_t retMaxBytes = evCfg.max_bytes;
        const uint64_t retTotalBytes = (uint64_t)retFiles * retMaxBytes;
        const uint64_t bundleBudgetBytes = (uint64_t)rta::diag::BundleSpec{}.budget_bytes;
        j << ",\"diagnostics\":{\"schema\":\"" << jesc(rta::diag::kBundleSchema)
          << "\",\"caseId\":\"" << jesc(caseId)
          << "\",\"sid\":\"" << jesc(sid)
          << "\",\"eventCounts\":{\"written\":" << (unsigned long long)evStats.lines
          << ",\"dropped\":" << (unsigned long long)evStats.dropped
          << ",\"rotations\":" << (unsigned long long)evStats.rotations
          << ",\"bytes\":" << (unsigned long long)evStats.bytes
          << ",\"recent\":" << (unsigned long long)recentEvCount
          << ",\"uiWritten\":" << (unsigned long long)uiStats.lines
          << ",\"uiDropped\":" << (unsigned long long)uiStats.dropped << "}"
          << ",\"retention\":{\"files\":" << retFiles
          << ",\"maxBytes\":" << (unsigned long long)retMaxBytes
          << ",\"totalMaxBytes\":" << (unsigned long long)retTotalBytes
          << ",\"logTailMaxBytes\":8192"
          << ",\"bundleBudgetBytes\":" << (unsigned long long)bundleBudgetBytes << "}}";
    }
    static const std::string tools = [] {
        std::string out="{";
        bool first=true;
        for (const char* name : {"ffmpeg","ffprobe"}) {
            const auto path=rta::audio::find_tool(name);
            std::string version;
            int rc=path.empty() ? -1 : rta::audio::run_hidden(rta::audio::widen("\""+path+"\" -version"),&version);
            version=version.substr(0,version.find('\n'));
            if(!first)out+=","; first=false;
            out+="\""+std::string(name)+"\":{\"available\":"+(rc==0?"true":"false")+",\"exit_code\":"+std::to_string(rc)+",\"version\":\""+jesc(rta::diag::redact_text(version))+"\"}";
        }
        return out+"}";
    }();
    j << ",\"tools\":" << tools;
    // 诊断通道状态：code 由 diag_start 给出真实失败原因（event_log / run_marker / dir_lock），
    // 不再把"运行标记写失败"也报成 event_log_unwritable（1.1.1 P0-3）。
    // secondary/dir 是**事实字段**：副实例把事件写进 instances/<sid>/，界面/诊断包要能自证。
    j << ",\"diagChannel\":{\"ok\":" << (rta::diag::diag_active()?"true":"false")
      << ",\"code\":\"" << jesc(g_diagStartup.ok?"":g_diagStartup.code)
      << "\",\"secondary\":" << (g_diagStartup.secondary?"true":"false")
      << ",\"dir\":\"" << jesc(rta::diag::redact_text(utf8_sanitize(g_diagStartup.dir), nullptr, false))
      << "\",\"sid\":\"" << jesc(g_diagStartup.sid)
      << "\",\"error\":\"" << jesc(rta::diag::redact_text(g_diagStartup.error))
      << "\",\"write_error\":\"" << jesc(rta::diag::redact_text(rta::diag::event_log().last_error())) << "\"}";
    if(!psSignal.empty()) {
        const auto safe=rta::diag::redact_text(psSignal,nullptr,false);
        j << ",\"effective_settings\":" << safe
          << ",\"settings_fingerprint\":\"" << rta::update::sha256_hex(safe) << "\"";
    } else j << ",\"effective_settings\":null,\"settings_fingerprint\":null";
    j << ",\"io\":{\"dry\":" << g_dbgDry.load() << ",\"dry_ms\":" << g_dbgDryMs.load()
      << ",\"writes\":" << g_dbgWr.load() << ",\"zero_writes\":" << g_dbgW0.load()
      << ",\"peak\":" << g_dbgPeak.load() << ",\"clip\":" << g_dbgClip.load() << "}";
    j << ",\"actions\":" << actions_json(50);
    j << ",\"lastError\":\"" << jesc(topErrorSafe) << "\"";
    j << "}";
    return j.str();
}

// ===========================================================================
// 诊断包组装（2026-11-11 抽出：/api/diagzip、/api/diagjson 与宿主反馈上传共用）
//
// 为什么必须抽出来共用：脱敏规则与预算只能写一遍。分叉一次就意味着
// 「用户导出的没问题、随反馈上传的漏了脱敏」—— feedback_redact.h 头注里记录过同类分叉。
// 三个入口只决定最后一步：zip_of()（导出压缩包）还是 bundle_json()（反馈后台上传）。
//
// 前提：diag_bundle_items() 里的日志已逐条脱敏（redact_text），本层不做第二次清洗。
// ===========================================================================
static rta::diag::BundleSpec diag_bundle_spec() {
    rta::diag::BundleSpec spec;
    spec.case_id = diag_case_id();
    spec.app_version = RLPLAYER_VERSION;
    spec.app_build = g_buildTime;
    spec.platform.os = rta::diag::os_version_string();
    spec.platform.arch = "arm64";
    spec.platform.cpu = rta::diag::cpu_brand();
    spec.run.pid = current_pid();
    spec.run.run_id = diag_sid();
    const auto previous = rta::diag::run_marker().previous();
    spec.run.known = previous.found;
    spec.run.clean_exit = previous.clean;
    spec.run.exit_reason = previous.found ? previous.reason_class() : "unknown_no_previous_marker";
    spec.cs.origin = "rtaweb";
    if (g_diagStartup.secondary)
        spec.notes.push_back("Secondary instance: this process runs while another instance owns the state dir; "
                             "its event log is isolated under instances/<sid>/ and must not be read as the primary session.");
    spec.redaction_note = "Structured fields and legacy logs are redacted before packaging; private bodies excluded.";
    if (!previous.found) spec.notes.push_back("Previous exit unknown: no previous marker; clean_exit is not proof of a prior clean shutdown.");
    return spec;
}

static std::vector<rta::diag::BundleEntry> diag_bundle_items() {
    std::vector<rta::diag::BundleEntry> items;
    items.push_back(rta::diag::make_entry("diag.json", diag_snapshot_json(true), rta::diag::EntryKind::Json, 100));
    auto event_text = [](rta::diag::EventLog& log) {
        return log.snapshot_text(); // full retained source; bundle records all trimming
    };
    items.push_back(rta::diag::make_entry("events.jsonl", event_text(rta::diag::event_log()), rta::diag::EntryKind::Jsonl, 80));
    items.push_back(rta::diag::make_entry("uievents.jsonl", event_text(diag_ui_log()), rta::diag::EntryKind::Jsonl, 60));
    // ★ 红线：只挑**已知文件名**，绝不整目录打包（避免把 rlplayer-llm.conf 之类带 key 的文件顺手塞进去）。
    for (const char* leaf : {"rlplayer-playback.log", "rlplayer-playback.log.1", "rlplayer-playback.log.2", "launcher.log"}) {
        std::ifstream f(path_in_exe_dir(leaf), std::ios::binary);
        if (!f) continue;
        std::string text((std::istreambuf_iterator<char>(f)), {});
        text = rta::diag::redact_text(utf8_sanitize(text), nullptr, false);
        items.push_back(rta::diag::make_entry(leaf, std::move(text), rta::diag::EntryKind::Log, 40));
    }
    return items;
}

// JSON feedback is escaped again inside the envelope. Keep a separate lower raw
// payload budget so the serialized JSON stays below the 8 MB backend limit.
static constexpr std::size_t kFeedbackJsonBudgetBytes = 5'500'000u;

static rta::diag::AssembleResult diag_bundle_assemble(rta::diag::BundleSpec spec,
                                                      std::vector<rta::diag::BundleEntry> items) {
    return rta::diag::assemble_with_report(spec, std::move(items),
        [&spec](const std::vector<rta::diag::MaterializedEntry>& entries) {
            return rta::diag::render_report_text_for_bundle(entries, spec,
                [](const std::string& code, rta::diag::CodeInfo& info) {
                    const auto* c = rta::diag::find_code(code);
                    if (!c) return false;
                    info.code = c->code;
                    info.stage = rta::diag::stage_name(c->stage);
                    info.name_zh = c->zh;
                    return true;
                });
        });
}

// 反馈后台上传用的单文件 JSON（契约见 tools/rlapp_core.h）。
// 失败（组装失败 / 超预算 / 无法序列化）一律返回空串，调用方据此拒绝上传。
std::string rlapp::diag_json(std::size_t budget_bytes) {
    auto spec = diag_bundle_spec();
    const std::size_t requested = budget_bytes > 0 ? budget_bytes : kFeedbackJsonBudgetBytes;
    spec.budget_bytes = std::min(requested, kFeedbackJsonBudgetBytes);
    auto result = diag_bundle_assemble(spec, diag_bundle_items());
    if (!result.ok || result.over_budget) return std::string();
    return rta::diag::bundle_json(result);
}

// ---------------- U4 第二步：测量麦克风校准（/api/miccal） ----------------
// 状态口径与 /api/settings 一致：**只存进程内**，不落盘。重启后要重新导入。
// 为什么先不落盘：校准表是用户临时挑的一个文件；只存路径会在「文件被删/被换掉」时
// 静默失效（测量照样跑、扣掉的却是另一个话筒的曲线）。后续若做持久化，应由设置页
// 显式选择 + 显式确认，而不是本端点顺手写 conf。
static std::mutex g_micCalMx;
static rta::dsp::MicCalTable g_micCal;

static rta::dsp::MicCalTable miccal_snapshot() {
    std::lock_guard<std::mutex> lk(g_micCalMx);
    return g_micCal;
}
static void miccal_store(const rta::dsp::MicCalTable& t) {
    std::lock_guard<std::mutex> lk(g_micCalMx);
    g_micCal = t;
}
static void miccal_reset() {
    std::lock_guard<std::mutex> lk(g_micCalMx);
    g_micCal = rta::dsp::MicCalTable{};
}

// 查询串取值（只读）：/api/miccal?path=... / clear=1
static std::string query_value(const std::string& path, const char* key) {
    const std::string pat1 = std::string("?") + key + "=";
    size_t pos = path.find(pat1);
    if (pos == std::string::npos) {
        const std::string pat2 = std::string("&") + key + "=";
        pos = path.find(pat2);
        if (pos == std::string::npos) return std::string();
        pos += pat2.size();
    } else {
        pos += pat1.size();
    }
    const size_t end = path.find('&', pos);
    return urlDecode(path.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
}

// 导入失败的唯一出口：400 + 稳定 code（前端/测试只认这个 code，不看中文原文）。
static std::string miccal_fail(const std::string& why, const std::string& detail) {
    rta::net::webui_set_status(400);
    std::ostringstream j;
    j << "{\"ok\":false,\"code\":\"miccal.parse_failed\",\"error\":\""
      << jesc(detail.empty() ? why : why + "：" + detail) << "\"}";
    return j.str();
}

// 导入成功的响应：严格按契约只回点数/幅度范围/解析形态（不回 success 以外的状态）。
// 2026-11-16（评审 P0-3）：miccal 在本分支是**只导入、未接线**的死状态。
// 现场证据：全仓库对 build_corrections(...) 的调用只存在于 tests/（生产链路一次没有），
// 房间测量在 /api/roomcorr/measure 里止于 MeasurementSessionResult（不产校正 IR），
// 所以 miccal_snapshot() 目前没有任何可以传进 build_corrections 的调用点。
// 与其让用户以为「导入了就参与校正」，这里如实标注 wired=false + 一句人话说明；
// 等测量→算校正的调用点落地时，把 wired 置 true 并删掉这句提示即可。
static constexpr bool kMicCalWired = false;
static constexpr const char* kMicCalWiredNote = "已导入，参与校正将在下一版接入";

static std::string miccal_import_json(const rta::dsp::MicCalTable& t) {
    std::ostringstream j;
    j << "{\"ok\":true"
      << ",\"n_points\":" << t.points.size()
      << ",\"min_db\":" << t.minDb
      << ",\"max_db\":" << t.maxDb
      << ",\"how\":\"" << jesc(t.how) << "\""
      << ",\"wired\":" << (kMicCalWired ? "true" : "false")
      << ",\"wired_note\":\"" << jesc(kMicCalWired ? "" : kMicCalWiredNote) << "\"}";
    return j.str();
}

// GET 状态：未导入时也是完整的空态（active=false / n_points=0 / path="空"），
// 前端不必靠字段缺失来判断。
static std::string miccal_stats_json(const rta::dsp::MicCalTable& t) {
    std::ostringstream j;
    j << "{\"ok\":true"
      << ",\"active\":" << (!t.points.empty() ? "true" : "false")
      << ",\"n_points\":" << t.points.size()
      << ",\"min_db\":" << (t.points.empty() ? 0.0 : t.minDb)
      << ",\"max_db\":" << (t.points.empty() ? 0.0 : t.maxDb)
      << ",\"path\":\"" << jesc(t.source) << "\""
      << ",\"how\":\"" << jesc(t.how) << "\""
      << ",\"wired\":" << (kMicCalWired ? "true" : "false")
      << ",\"wired_note\":\"" << jesc(kMicCalWired ? "" : kMicCalWiredNote) << "\"}";
    return j.str();
}

// ---------------- U16（上游 v3.3.11）：工作台命名配置档（/api/profiles）----------------
//
// 上游语义（src/net/workbench_config.h + src/net/workbench_profiles.h@v3.3.11）：
//   * audio_keys() 是工作台能切的**全部**听感/链路键；
//   * profile_key() 在 audio_keys() 上再排除 backend/device/buffer/upnpdev/gpuvendor ——
//     切档不能抢输出设备与独占，否则"对比听感"会变成"制造事故"；
//   * 配置档只存处理参数；音量、曲目与播放位置永远不进档。
//
// mac 落点：runtime_state_dir()（rlplayer-settings.conf 所在目录，path_in_exe_dir 同口径），
// 不另建目录；写盘用「临时文件 + rename」，避免半写文件把用户全部档弄丢。
// 读回来的档逐键过滤：存档只写白名单；外来/手改文件里的危险键、macOS 不支持的键与
// 非法值在 apply 响应里如实列进 skipped，绝不静默生效。
struct WorkbenchProfileEntry {
    std::string id, name, eq_id;
    long long created_at = 0;
    std::map<std::string, std::string> keys;
};

struct WorkbenchProfileBook {
    bool loaded = false;
    std::string load_error;
    std::string active;
    int next_id = 1;
    std::vector<WorkbenchProfileEntry> entries;
};

static WorkbenchProfileBook g_profileBook;

static std::mutex& profile_book_mutex() {
    static std::mutex m;
    return m;
}

// 与上游 workbench_config.h 的 audio_keys() 逐字一致（按字母序，序列化稳定）。
static const std::set<std::string>& profile_audio_keys() {
    static const std::set<std::string> keys = {
        "ahmbits", "atten", "backend", "bits", "buffer", "channels", "cleanup", "cleanup_auto",
        "cleanup_noise_db", "cleanup_strength", "device", "directsdm", "dsd", "dsd2stage",
        "dsdconv", "dsdkind", "dsdnative", "eq", "filter", "filterNx", "gpuvendor", "ir",
        "irgpu", "isp", "loudness", "modcut", "moddith", "modfamily", "modorder", "oobgain",
        "phase", "rate", "rateFamilyPolicy", "rgclip", "rgmode", "roomcorrauto", "sdmfilt",
        "sdmfiltnx", "shaper", "taps", "transition", "trim", "twostage", "upnpdev"
    };
    return keys;
}

// 上游 profile_key()：白名单内，且**排除**输出设备/独占/缓冲这几个会改变物理端点的键。
static bool profile_key_ok(const std::string& k) {
    if (profile_audio_keys().count(k) == 0) return false;
    return k != "backend" && k != "device" && k != "buffer" &&
           k != "upnpdev" && k != "gpuvendor";
}

// macOS 设置层真正会写盘的音频键：上游白名单里 platform 专属的 cleanup/roomcorrauto/rgclip
// 本平台没有对应实现，存档时不臆造它们的值（应用时遇到就如实 skip）。
static bool profile_platform_key(const std::string& k) {
    if (!profile_key_ok(k)) return false;
    return k != "roomcorrauto" && k != "rgclip" && k != "cleanup" && k != "cleanup_auto" &&
           k != "cleanup_strength" && k != "cleanup_noise_db";
}

static std::string profile_num(double value) {
    std::ostringstream out;
    out.precision(15);
    out << value;
    return out.str();
}

// RFC 3986 组件编码（配置档值可能含中文路径、& 与 =）。
static std::string profile_pct(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (safe) { out += (char)c; continue; }
        out += '%';
        out += hex[c >> 4];
        out += hex[c & 0x0F];
    }
    return out;
}

// 设置层「当前值」：conf 全量过 parseForm（与起播/设置页同一套解析），缺键用 PlayParams 默认值。
// 这样存出来的是**完整**档，而不是"用户恰好改过的那几个键" —— 应用后才能整链还原。
static PlayParams profile_current_params() {
    const auto conf = load_conf_map();
    std::string body;
    for (const auto& kv : conf)
        body += profile_pct(kv.first) + "=" + profile_pct(kv.second) + "&";
    return parseForm(body);
}

static std::map<std::string, std::string> profile_snapshot_keys() {
    const PlayParams p = profile_current_params();
    std::map<std::string, std::string> v;
    auto put = [&v](const char* k, const std::string& value) {
        if (profile_platform_key(k)) v[k] = value;
    };
    put("filter", p.filter);
    put("filterNx", p.filterNx);
    put("rate", p.rate.empty() ? std::string("max") : p.rate);
    put("rateFamilyPolicy", p.rateFamilyPolicy);
    put("dsd", std::to_string(p.dsd));
    put("dsdnative", p.dsdNative ? "1" : "0");
    put("directsdm", p.directSdm ? "1" : "0");
    put("shaper", p.shaper);
    put("twostage", p.twoStage ? "1" : "0");
    put("taps", std::to_string(p.taps));
    put("atten", profile_num(p.atten));
    put("transition", profile_num(p.transition));
    put("phase", p.phase);
    put("modorder", std::to_string(p.modOrder));
    put("modfamily", p.modFamily);
    put("modcut", profile_num(p.modCutoff));
    put("moddith", profile_num(p.modDither));
    put("oobgain", profile_num(p.oobGain));
    put("ahmbits", std::to_string(p.ahmBits));
    put("sdmfilt", p.sdmFilter);
    put("sdmfiltnx", p.sdmFilterNx);
    put("isp", p.isp ? "1" : "0");
    put("eq", p.eqFile);
    put("ir", p.convIr);
    put("irgpu", p.convGpu ? "1" : "0");
    put("loudness", p.loudness ? "1" : "0");
    put("rgmode", p.rgMode);
    put("dsdkind", p.dsdKind);
    put("dsdconv", p.dsdConv);
    put("dsd2stage", p.dsd2Stage ? "1" : "0");
    put("bits", std::to_string(p.bits));
    put("channels", std::to_string(p.outChannels));
    std::string trims;
    for (int i = 0; i < 8; ++i) {
        if (i) trims += ',';
        trims += profile_num(p.trim[i]);
    }
    put("trim", trims);
    return v;
}

static bool profile_valid_name(const std::string& s) {
    if (s.empty() || s.size() > 140 || !valid_utf8(s)) return false;
    if (s.find_first_not_of(' ') == std::string::npos) return false;
    for (unsigned char c : s)
        if (c < 32 || c == 127) return false;
    return true;
}

static std::string profile_file_path() {
    return path_in_exe_dir("rlplayer-workbench-profiles.json");
}

static std::string profile_keys_json(const std::map<std::string, std::string>& keys) {
    std::string text = "{";
    for (const auto& kv : keys) {
        if (!profile_key_ok(kv.first)) continue;
        if (text.size() > 1) text += ',';
        text += '"' + jesc(kv.first) + "\":\"" + jesc(kv.second) + '"';
    }
    return text + '}';
}

static std::string profile_entry_json(const WorkbenchProfileEntry& e) {
    std::ostringstream j;
    j << "{\"id\":\"" << jesc(e.id) << "\",\"name\":\"" << jesc(e.name)
      << "\",\"createdAt\":" << e.created_at;
    if (!e.eq_id.empty()) j << ",\"eqId\":\"" << jesc(e.eq_id) << '"';
    j << ",\"keys\":" << profile_keys_json(e.keys) << '}';
    return j.str();
}

static std::string profile_entries_json() {
    std::string text = "[";
    for (size_t i = 0; i < g_profileBook.entries.size(); ++i) {
        if (i) text += ',';
        text += profile_entry_json(g_profileBook.entries[i]);
    }
    return text + ']';
}

static std::string profile_list_json() {
    return "{\"ok\":true,\"active\":\"" + jesc(g_profileBook.active) +
           "\",\"profiles\":" + profile_entries_json() + '}';
}

static std::string profile_json_error(int code, const std::string& err_code,
                                      const std::string& text) {
    rta::net::webui_set_status(code);
    return "{\"ok\":false,\"code\":\"" + jesc(err_code) + "\",\"error\":\"" + jesc(text) + "\"}";
}

// 档文件读取：坏文件绝不覆盖（保留原文件并如实报错），空/缺文件就是空态。
static bool profile_book_load() {
    WorkbenchProfileBook& b = g_profileBook;
    if (b.loaded) return b.load_error.empty();
    b.loaded = true;
    const std::string path = profile_file_path();
    auto bad = [&](const std::string& why) -> bool {
        b.load_error = "配置档文件损坏，已保留原文件：" + why;
        b.entries.clear();
        b.active.clear();
        return false;
    };
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        // 没有档文件 = 空态（首次保存时才创建）；文件存在却打不开 = 权限问题，不能当空态。
        std::error_code exists_ec;
        if (fs::exists(fs::u8path(path), exists_ec)) return bad("无法读取档文件（请检查目录权限）");
        return true;
    }
    std::string bytes, line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        bytes += line;
        bytes += '\n';
    }
    const rta::net::Json j = rta::net::json_parse(bytes);
    if (j.type != rta::net::Json::Obj || j["version"].n() != 1 ||
        j["profiles"].type != rta::net::Json::Arr || j["profiles"].size() > 512)
        return bad("不是有效的 v1 JSON 档文件");
    std::set<std::string> ids;
    int max_id = 0;
    for (const auto& x : j["profiles"].arr) {
        if (x.type != rta::net::Json::Obj) return bad("档条目不是对象");
        const std::string id = x["id"].s();
        if (id.empty() || !ids.insert(id).second) return bad("档 id 为空或重复");
        const std::string name = x["name"].s();
        if (!profile_valid_name(name)) return bad("档名无效");
        if (x["keys"].type != rta::net::Json::Obj) return bad("档 keys 不是对象");
        WorkbenchProfileEntry e;
        e.id = id;
        e.name = name;
        e.eq_id = x["eqId"].s();
        e.created_at = (long long)x["createdAt"].n();
        for (const auto& kv : x["keys"].obj) {
            if (kv.second.type != rta::net::Json::Str) continue;
            e.keys[kv.first] = kv.second.str;   // 原样读回；apply 时逐键过滤
        }
        if (id.size() > 1 && id[0] == 'p') {
            bool digits = true;
            for (size_t i = 1; i < id.size(); ++i)
                if (id[i] < '0' || id[i] > '9') { digits = false; break; }
            if (digits) max_id = std::max(max_id, std::atoi(id.c_str() + 1));
        }
        b.entries.push_back(std::move(e));
    }
    b.active = j["active"].s();
    if (ids.count(b.active) == 0) b.active.clear();
    b.next_id = std::max((int)j["nextId"].n(), max_id + 1);
    if (b.next_id < 1) b.next_id = 1;
    return true;
}

static bool profile_book_persist() {
    std::ostringstream j;
    j << "{\"version\":1,\"nextId\":" << g_profileBook.next_id
      << ",\"active\":\"" << jesc(g_profileBook.active) << "\",\"profiles\":"
      << profile_entries_json() << "}\n";
    const std::string path = profile_file_path();
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << j.str();
        if (!out.good()) { out.close(); std::remove(tmp.c_str()); return false; }
    }
    std::error_code ec;
    fs::rename(fs::u8path(tmp), fs::u8path(path), ec);
    if (!ec) return true;
    // rename 在极端文件系统上可能失败：退回直接写，仍失败就如实 false（调用方回滚内存）。
    ec.clear();
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) { std::remove(tmp.c_str()); return false; }
        out << j.str();
        if (!out.good()) { out.close(); std::remove(tmp.c_str()); return false; }
    }
    std::remove(tmp.c_str());
    return true;
}

static std::string handle(const rta::net::HttpRequest& rq, std::string& ct);   // 定义在下方

// /api/profiles：GET 列表；POST 走 save / apply / delete 三个动作。
static std::string profile_request(const std::string& raw_path, const std::string& method) {
    std::map<std::string, std::string> query;
    const size_t qpos = raw_path.find('?');
    if (qpos != std::string::npos) {
        std::istringstream is(raw_path.substr(qpos + 1));
        std::string tok;
        while (std::getline(is, tok, '&')) {
            if (tok.empty()) continue;
            const size_t e = tok.find('=');
            const std::string k = urlDecode(e == std::string::npos ? tok : tok.substr(0, e));
            const std::string v = e == std::string::npos ? std::string() : urlDecode(tok.substr(e + 1));
            if (k.empty()) continue;
            if (query.count(k)) return profile_json_error(400, "profiles.bad_request", "重复参数：" + k);
            query[k] = v;
        }
    }
    std::unique_lock<std::mutex> lock(profile_book_mutex());
    if (!profile_book_load())
        return profile_json_error(500, "profiles.load_failed", g_profileBook.load_error);
    if (method != "POST") return profile_list_json();   // GET：只读（带动作参数由 405 闸门拦下）

    int found = 0;
    std::string action, action_value;
    for (const char* a : {"save", "apply", "delete"}) {
        auto it = query.find(a);
        if (it == query.end()) continue;
        ++found;
        action = a;
        action_value = it->second;
    }
    if (found == 0)
        return profile_json_error(400, "profiles.bad_action", "缺少动作参数：save / apply / delete");
    if (found > 1)
        return profile_json_error(400, "profiles.bad_action", "一次请求只能带一个动作");

    if (action == "save") {
        const std::string name = action_value;
        if (!profile_valid_name(name))
            return profile_json_error(400, "profiles.bad_name",
                                      "配置档名称不能为空、不能超过 140 字节，且不含控制字符");
        const WorkbenchProfileBook previous = g_profileBook;
        WorkbenchProfileEntry e;
        e.id = "p" + std::to_string(g_profileBook.next_id++);
        e.name = name;
        e.created_at = (long long)std::time(nullptr);
        e.keys = profile_snapshot_keys();
        if (!g_peq) peq_load_current();
        if (g_peq) {
            const rta::dsp::PeqSettings peq = g_peq->settings();
            // EQ 快照的可见标识（只记方案名，不复制频段）；Flat = 没有自定义 EQ，不必写进档。
            if (!peq.presetName.empty() && peq.presetName != "Flat") e.eq_id = peq.presetName;
        }
        g_profileBook.entries.push_back(std::move(e));
        g_profileBook.active = g_profileBook.entries.back().id;
        if (!profile_book_persist()) {
            g_profileBook = previous;
            return profile_json_error(500, "profiles.persist_failed",
                                      "配置档保存失败（请检查 state 目录权限）");
        }
        return "{\"ok\":true,\"saved\":\"" + jesc(g_profileBook.active) + "\",\"active\":\"" +
               jesc(g_profileBook.active) + "\",\"profiles\":" + profile_entries_json() + '}';
    }

    if (action == "delete") {
        const std::string id = action_value;
        auto it = std::find_if(g_profileBook.entries.begin(), g_profileBook.entries.end(),
                               [&](const WorkbenchProfileEntry& p) { return p.id == id; });
        if (it == g_profileBook.entries.end())
            return profile_json_error(404, "profiles.not_found", "没有这个配置档：" + id);
        const WorkbenchProfileBook previous = g_profileBook;
        const std::string deleted = it->id;
        g_profileBook.entries.erase(it);
        if (g_profileBook.active == deleted) g_profileBook.active.clear();
        if (!profile_book_persist()) {
            g_profileBook = previous;
            return profile_json_error(500, "profiles.persist_failed",
                                      "配置档删除失败（请检查 state 目录权限）");
        }
        return "{\"ok\":true,\"deleted\":\"" + jesc(deleted) + "\",\"active\":\"" +
               jesc(g_profileBook.active) + "\",\"profiles\":" + profile_entries_json() + '}';
    }

    // ---- apply：档内键合并写回设置层（复用 /api/settings 的合并/热重载语义）----
    const std::string id = action_value;
    auto it = std::find_if(g_profileBook.entries.begin(), g_profileBook.entries.end(),
                           [&](const WorkbenchProfileEntry& p) { return p.id == id; });
    if (it == g_profileBook.entries.end())
        return profile_json_error(404, "profiles.not_found", "没有这个配置档：" + id);
    const WorkbenchProfileEntry entry = *it;
    lock.unlock();   // 设置层写入可能触发热重载；不要拿着档锁等音频线程

    std::string body;
    std::vector<std::pair<std::string, std::string>> candidates, skipped;
    for (const auto& kv : entry.keys) {
        if (!profile_key_ok(kv.first)) {
            skipped.emplace_back(kv.first, "切档不接受此键（输出设备 / 独占 / 缓冲）");
            continue;
        }
        if (kv.first == "rateFamilyPolicy" && !rta::audio::valid_rate_family_policy(kv.second)) {
            skipped.emplace_back(kv.first, "rateFamilyPolicy 只接受 prefer / strict / compatible");
            continue;
        }
        body += profile_pct(kv.first) + "=" + profile_pct(kv.second) + "&";
        candidates.emplace_back(kv.first, kv.second);
    }

    std::vector<std::string> applied;
    std::string error_text, error_code;
    if (!body.empty()) {
        rta::net::HttpRequest sub;
        sub.method = "POST";
        sub.path = "/api/settings";
        sub.body = body;
        std::string sub_ct;
        const std::string out = handle(sub, sub_ct);
        const rta::net::Json sj = rta::net::json_parse(out);
        const bool ok = sj.has("ok") && sj["ok"].type == rta::net::Json::Bool && sj["ok"].b;
        if (!ok) {
            error_text = sj["error"].s();
            error_code = sj["code"].s();
            if (error_text.empty()) error_text = "设置层拒绝了该配置档";
        } else {
            const rta::net::Json& kv = sj["kv"];
            for (const auto& c : candidates) {
                if (kv.has(c.first) && kv[c.first].s() == c.second) applied.push_back(c.first);
                else skipped.emplace_back(c.first, "设置层未接受该键（白名单或准入闸门）");
            }
        }
    }
    if (!error_text.empty()) {
        const int st = rta::net::webui_status_slot()->load();
        rta::net::webui_set_status(st == 422 ? 422 : 400);
        return "{\"ok\":false,\"code\":\"profiles.apply_rejected\",\"upstreamCode\":\"" +
               jesc(error_code) + "\",\"error\":\"" + jesc(error_text) + "\"}";
    }

    lock.lock();
    auto again = std::find_if(g_profileBook.entries.begin(), g_profileBook.entries.end(),
                              [&](const WorkbenchProfileEntry& p) { return p.id == id; });
    const bool still_there = again != g_profileBook.entries.end();
    if (still_there) {
        const WorkbenchProfileBook previous = g_profileBook;
        g_profileBook.active = id;
        if (!profile_book_persist()) {
            g_profileBook = previous;
            return profile_json_error(500, "profiles.persist_failed",
                                      "设置已应用，但配置档状态保存失败（请检查 state 目录权限）");
        }
    }
    std::ostringstream j;
    j << "{\"ok\":true,\"active\":\"" << jesc(g_profileBook.active) << "\",\"applied\":[";
    for (size_t i = 0; i < applied.size(); ++i) {
        if (i) j << ',';
        j << '"' << jesc(applied[i]) << '"';
    }
    j << "],\"skipped\":[";
    for (size_t i = 0; i < skipped.size(); ++i) {
        if (i) j << ',';
        j << "{\"key\":\"" << jesc(skipped[i].first) << "\",\"reason\":\""
          << jesc(skipped[i].second) << "\"}";
    }
    j << ']';
    if (!still_there) j << ",\"note\":\"配置档在应用过程中被删除，设置已写入\"";
    j << '}';
    return j.str();
}


static std::string handle(const rta::net::HttpRequest& rq, std::string& ct) {
    auto& ps = g_ps;

    // ---- 副作用端点强制 POST（见上方注释）----
    // ★ GET 副作用判定不是"查表就完"，还要看参数：
    //   * /api/writeback 的 GET 是**纯只读预览**（writeback_preview_scan，不跑 ffmpeg、不写文件）；
    //   * /api/settings 的 GET 只是读当前设置（POST 才落盘）；
    //   * /api/peq 的 GET 只读状态（POST 才热更新+落盘）；
    //   带显式副作用参数（dry=0 / apply=1 / action=…）的 GET 一律仍按副作用处理。
    auto hasSideEffectQuery = [&](const std::string& p) {
        const size_t q = p.find('?');
        if (q == std::string::npos) return false;
        const std::string qs = p.substr(q);
        auto has = [&](const char* needle) { return qs.find(needle) != std::string::npos; };
        if (has("apply=1") || has("apply=true")) return true;
        if (has("action=")) return true;
        if (p.rfind("/api/writeback", 0) == 0 && !has("dry=1") && !has("dry=true") && qs.size() > 1) return true;
        return false;
    };
    auto getReadOnlyOk = [&](const std::string& p) {
        if (hasSideEffectQuery(p)) return false;
        // 流媒体配置读取/已保存服务器连通性测试不修改配置；不能被 /api/src 总前缀误拦。
        if (p == "/api/src/config" || p.rfind("/api/src/config?", 0) == 0 ||
            p == "/api/src/ping" || p.rfind("/api/src/ping?", 0) == 0) return true;
        if (p.rfind("/api/writeback", 0) == 0) return p.rfind("/api/writeback/status", 0) != 0;  // 预览端点
        if (p.rfind("/api/settings", 0) == 0) return true;
        if (p.rfind("/api/peq", 0) == 0) return p.rfind("/api/peq/preset", 0) != 0;
        // U4：/api/miccal 的 GET 只允许无副作用参数的状态查询。导入与清除必须 POST；
        // 一个 <img src>...?clear=1 绝不能把用户的校准表清掉。
        if (p.rfind("/api/miccal", 0) == 0) {
            const size_t q = p.find('?');
            if (q == std::string::npos) return true;
            const std::string qs = p.substr(q);
            if (qs.find("clear=") != std::string::npos || qs.find("path=") != std::string::npos)
                return false;
            return true;
        }
        // U16：/api/profiles 的 GET 只允许**无参数**列表查询；save/apply/delete 必须 POST
        //（一个 <img src=.../api/profiles?delete=p1> 绝不能删掉用户的档）。
        if (p.rfind("/api/profiles", 0) == 0) return p.find('?') == std::string::npos;
        return false;
    };
    // 注意：/api/fav 既要有 GET 列表（/api/fav/list）又要有 POST 切换，所以先判豁免。
    if (!is_side_effect_exempt(rq.path) && !getReadOnlyOk(rq.path) &&
        is_side_effect_path(rq.path) && rq.method != "POST") {
        ct = "application/json; charset=utf-8";
        rta::net::webui_set_status(405);   // 状态行由 webui 写（见 webui.h 的 webui_set_status）
        return std::string("{\"ok\":false,\"error\":\"Method Not Allowed：") +
               (rq.method.empty() ? std::string("?") : rq.method) +
               " 不支持，" + rq.path.substr(0, rq.path.find('?')) + " 只接受 POST\"}";
    }

    if (rq.path.rfind("/favicon", 0) == 0) {
        ct = "image/png";
        return std::string(reinterpret_cast<const char*>(rta::net::kAppIconPng), rta::net::kAppIconPngSize);
    }
    if (rq.path.rfind("/app.js", 0) == 0) {
        ct = "application/javascript; charset=utf-8";
        return std::string(rta::net::rta_ui_script());
    }
    if (rq.path == "/" || rq.path == "/index.html") {
        ct = "text/html; charset=utf-8";
        return page();
    }

    if (rq.path.rfind("/api/files", 0) == 0) {
        ct = "application/json; charset=utf-8";
        // 默认位置：音乐库的第一个根目录（而不是磁盘根 —— 那样打开就是空的）
        //
        // 2026-10-26 BUG 修复（根因 c，用户截图「点文件夹显示目录不存在」的最后一环）：
        //   原来无脑取 roots().front()，拿到就直接 exists 判定，不存在就报「目录不存在」。
        //   conf 里一旦存了相对根（./data），.app 双击启动 cwd=/ ⟹ ./data 解析成 /data ⟹
        //   永远不存在 ⟹ 用户点「文件夹」永远看到「目录不存在」，而曲库照样能播（索引里
        //   69 首都在），现象极其割裂。
        //   现在：不带 ?dir= 时按 roots 顺序挑**第一个真实存在**的根；一个都不存在才回退
        //   $HOME（见下）。用户**显式**传了 ?dir=X 而 X 不存在时仍然如实报错（不偷换目录），
        //   否则用户会以为自己的目录被打开了，实际看的是别处。
        std::string dir;
        const size_t q = rq.path.find("?dir=");
        if (q != std::string::npos) dir = urlDecode(rq.path.substr(q + 5));
        if (dir.empty()) {
            const auto roots = Library::instance().roots();
            std::error_code rec;
            for (const auto& r : roots) {
                // 坏根（相对路径 / 已删除 / 外接盘掉线）跳过，继续找下一个真实存在的
                if (fs::is_directory(r, rec)) { dir = r; break; }
            }
        }
        if (dir.empty()) {
            // 2026-10-25（默认目录纠正）：原来兜底写死 "C:\Users"，macOS 上这个路径
            // 不存在 ⟹ 文件浏览器打开就报「目录不存在」。
            // 现在按平台：macOS 落到 $HOME（用户主目录，一定有），Windows 保留原语义。
#if defined(__APPLE__)
            if (const char* home = std::getenv("HOME")) dir = home;
            if (dir.empty()) dir = "/Users";
#else
            dir = "C:\\Users";
#endif
        }
        if (!valid_utf8(dir)) return utf8_path_reject(dir);   // F1：目录名进 fs 前先校验

        std::error_code ec;
        // 2026-10-26：错误信息必须**带上路径**。原来只说「目录不存在」，把根因藏起来 ——
        //   用户/我们根本看不出是哪个目录坏了（本 BUG 里真正坏的是 conf 里的相对根
        //   "./data"，但界面只显示一句没有主语的「目录不存在」，所以一直排查不动）。
        if (!fs::is_directory(dir, ec)) {
            return "{\"ok\":false,\"error\":\"" + jesc("目录不存在: " + dir) + "\"}";
        }
        std::vector<std::string> dirs, files;
        for (auto& e : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
            const std::string name = pathToUtf8(e.path().filename());
            if (!name.empty() && name[0] == '.') continue;
            std::string ext = pathToUtf8(e.path().extension());
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            if (e.is_directory(ec)) dirs.push_back(name);
            else {
                static const char* kAudioExt[] = {
                    ".wav", ".wave", ".flac", ".alac", ".m4a", ".mp3", ".aac", ".ogg", ".opus",
                    ".wma", ".ape", ".wv", ".dsf", ".dff", ".aif", ".aiff", ".aifc", ".caf", ".mka"
                };
                for (const char* x : kAudioExt) if (ext == x) { files.push_back(name); break; }
            }
        }
        std::sort(dirs.begin(), dirs.end());
        std::sort(files.begin(), files.end());

        std::ostringstream j;
        j << "{\"ok\":true,\"dir\":\"" << jesc(dir) << "\",\"dirs\":[";
        for (size_t i = 0; i < dirs.size(); ++i) { if (i) j << ","; j << "\"" << jesc(dirs[i]) << "\""; }
        j << "],\"files\":[";
        for (size_t i = 0; i < files.size(); ++i) { if (i) j << ","; j << "\"" << jesc(files[i]) << "\""; }
        j << "]}";
        return j.str();
    }

    // ---------------- 本地音乐库（专辑 / 艺术家 / 搜索）----------------
    // 设计取向参考 Roon：以「专辑」为一等公民，而不是让用户翻目录树。
    // ---- 单曲音质体检（F-5 接线；2026-10-27；1.1.4 升级为 /api/health + 缓存/并发/取消）----
    // 路由在下方统一走 handle_health_analysis()；旧的 /api/track/health 保留为同义别名。
    // 为什么走服务端而不是让前端自己算：分析是 CPU 密集（DSD 几百 MB），前端只负责画数字。
    // ⚠️ 只读端点：不改文件；只写进程内分析缓存（不落盘）。
    // ---- 艺人头像（F-4 / R-6；2026-10-27）----
    // GET /api/artist/image?who=<艺人名>[&refresh=1]
    //   200 + 图片字节（Content-Type 按魔数定）—— 命中
    //   404 + JSON 原因                      —— 没找到（前端 onerror 露回首字母）
    // 为什么只保留这一个端点（不另加 /api/artist/apifill）：
    //   两处真相会打架（HANDOVER §4.5）。头像的「多源」由 artwork.h 的能力矩阵统一调度，
    //   调用方永远只问这一个 URL，源顺序的调整不需要改前端。
    // 缓存：用 runtime_state_dir()/artistcache（与 covercache 同风格），绝不写进 .app 包内。
    if (rq.path.rfind("/api/artist/image", 0) == 0) {
        std::string who;
        bool refresh = false;
        {
            const size_t q = rq.path.find("?who=");
            if (q != std::string::npos) {
                std::string rest = rq.path.substr(q + 5);
                const size_t amp = rest.find("&refresh=");
                if (amp != std::string::npos) {
                    refresh = rest.compare(amp + 9, 1, "1") == 0;
                    rest = rest.substr(0, amp);
                }
                who = urlDecode(rest);
            }
        }
        if (who.empty()) {
            ct = "application/json; charset=utf-8";
            rta::net::webui_set_status(400);
            return "{\"ok\":false,\"error\":\"未指定 who\"}";
        }
        if (!valid_utf8(who)) return utf8_path_reject(who);
        rta::meta::ArtworkOpts aopts;
        aopts.cacheDir = path_in_exe_dir("artistcache");
        aopts.useCache = !refresh;
        // 源开关沿用既有设置（与 /api/enrich 同一套 srcOn 语义：
        // MetaSettings.srcOn 是「注册表 id → 开关」，缺省 true，不要写死具体源名）
        aopts.srcOn = meta_settings_load().srcOn;
        aopts.order  = meta_settings_load().order;   // 1.1.4-beta3：头像候选链同样按用户顺序
        const rta::meta::ArtistImageResult r = rta::meta::artwork_fetch_artist_image(who, aopts);
        if (!r.ok || r.bytes.empty()) {
            ct = "application/json; charset=utf-8";
            rta::net::webui_set_status(404);
            std::ostringstream j;
            j << "{\"ok\":false,\"who\":\"" << jesc(who) << "\",\"error\":\"未找到该艺人头像\""
              << ",\"tried\":[";
            for (size_t i = 0; i < r.tried.size(); ++i) {
                if (i) j << ",";
                j << "{\"src\":\"" << jesc(r.tried[i].source) << "\",\"ok\":"
                  << (r.tried[i].ok ? "true" : "false")
                  << ",\"reason\":\"" << jesc(r.tried[i].reason) << "\"}";
            }
            j << "]}";
            return j.str();
        }
        // Content-Type 按**魔数**定，不信 URL 后缀（错误页伪装成 .jpg 的情况真实存在）
        const unsigned char* b = (const unsigned char*)r.bytes.data();
        const size_t n = r.bytes.size();
        const char* magicCt = image_content_type_by_magic(b, n);
        if (magicCt) {
            ct = magicCt;
        } else {
            ct = "application/json; charset=utf-8";
            rta::net::webui_set_status(502);
            return "{\"ok\":false,\"error\":\"取回的内容不是有效图片（无 PNG/JPEG/WEBP/GIF 魔数）\"}";
        }
        // 2026-11-08（beta7 #3）：头像命中同样长缓存（本地 artistcache 化名，1h 内不重复拉取；
        // refresh=1 会换 URL 语义以外的内容，但 1h 的旧图可接受，且用户可手动刷新）。
        rta::net::webui_set_cache_control("public, max-age=3600");
        return r.bytes;
    }

    // ---------------- U4 第二步：/api/miccal（测量麦克风校准）----------------
    // GET  /api/miccal            读状态：active / n_points / min_db / max_db / path / how
    // POST /api/miccal?path=<绝对路径>  导入：200 {ok:true,n_points,min_db,max_db,how}
    //                                    失败：400 {ok:false,code:"miccal.parse_failed",error}
    // POST /api/miccal?clear=1    清除：{ok:true,active:false}
    //
    // 失败语义：**先解析成功再换表** —— 坏文件/路径错误不能把用户已经导入的表清掉，
    // 否则一次误点会让下一次测量悄悄少扣校准。
    if (rq.path.rfind("/api/miccal", 0) == 0) {
        ct = "application/json; charset=utf-8";
        if (rq.method == "POST") {
            const std::string clear = query_value(rq.path, "clear");
            // 只认显式 clear=1/true：其它取值（clear=0、clear=）一律按「没带清除」处理，
            // 避免任何非空值都能把用户的校准表清掉。
            if (clear == "1" || clear == "true") {
                miccal_reset();
                play_log("MICCAL clear");
                return "{\"ok\":true,\"active\":false}";
            }
            const std::string path = query_value(rq.path, "path");
            if (path.empty()) return miccal_fail("未指定校准文件路径", "");
            // F1 同一条口径：进入 fs 之前先校验 UTF-8；中文路径交给 u8path，绝不自己拼。
            if (!valid_utf8(path)) return miccal_fail("校准文件路径编码非法（要求 UTF-8）", path);
            fs::path p;
            try {
                p = fs::u8path(path);
            } catch (...) {
                return miccal_fail("校准文件路径无法解析", path);
            }
            if (!p.is_absolute()) return miccal_fail("校准文件路径必须是绝对路径", path);
            std::error_code ec;
            if (!fs::is_regular_file(p, ec))
                return miccal_fail("校准文件不存在或不是普通文件", path);
            if (::access(path.c_str(), R_OK) != 0)
                return miccal_fail("校准文件不可读（权限不足）", path);
            rta::dsp::MicCalTable loaded;
            if (!rta::dsp::mic_cal_load(path, loaded))
                return miccal_fail(
                    "无法解析校准文件（至少需要 3 个有效的「频率 Hz + 幅度 dB」数据点）", path);
            miccal_store(loaded);
            play_log("MICCAL import path=" + path + " n=" + std::to_string(loaded.points.size()));
            return miccal_import_json(loaded);
        }
        return miccal_stats_json(miccal_snapshot());
    }

    // ---------------- R-1 房间测量（铁律 1：确认前绝不发声）----------------
    // GET  /api/roomcorr/layouts          可选布局
    // GET  /api/roomcorr/plan?layout=&sec= 只读计划（设备/时长/电平/横幅），**不打开设备**
    // POST /api/roomcorr/measure?...&confirm=1  真正测量；缺 confirm 回 428
    // POST /api/roomcorr/cancel           取消
    // GET  /api/roomcorr/status           进度与结果
    if (rq.path.rfind("/api/roomcorr", 0) == 0) {
        ct = "application/json; charset=utf-8";
        static rta::dsp::RoomMeasureController s_room;
        auto qs = [&](const char* key) -> std::string {
            const std::string pat = std::string("?") + key + "=";
            size_t pos = rq.path.find(pat);
            if (pos == std::string::npos) {
                const std::string pat2 = std::string("&") + key + "=";
                pos = rq.path.find(pat2);
                if (pos == std::string::npos) return {};
                pos += pat2.size();
            } else {
                pos += pat.size();
            }
            const size_t end = rq.path.find('&', pos);
            return urlDecode(rq.path.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
        };

        if (rq.path.rfind("/api/roomcorr/layouts", 0) == 0) {
            std::ostringstream j;
            j << "{\"ok\":true,\"layouts\":[";
            bool first = true;
            for (const auto& l : rta::dsp::room_layouts()) {
                if (!first) j << ",";
                first = false;
                j << "{\"name\":\"" << jesc(l.name ? l.name : "") << "\",\"ch\":" << l.chCount
                  << ",\"sub\":" << (l.sub ? "true" : "false") << "}";
            }
            j << "]}";
            return j.str();
        }
        if (rq.path.rfind("/api/roomcorr/plan", 0) == 0) {
            std::string layout = qs("layout");
            const std::string secs = qs("sec");
            double sec = secs.empty() ? 6.0 : atof(secs.c_str());
            std::string playDev, capDev;
            const auto devs = mac_enum_devices();
            for (const auto& d : devs) if (d.isDefault) { playDev = d.name; break; }
            const auto caps = rta::platform::CoreAudioInput::enumerate_capture(false);
            if (!caps.empty()) capDev = caps[0].name;
            const auto plan = rta::dsp::room_make_plan(layout, sec, 800.0, playDev, capDev);
            std::ostringstream j;
            j << "{\"ok\":" << (plan.ok ? "true" : "false")
              << ",\"error\":\"" << jesc(plan.error) << "\""
              << ",\"layout\":\"" << jesc(plan.layout) << "\""
              << ",\"chCount\":" << plan.chCount
              << ",\"sweepSeconds\":" << plan.sweepSeconds
              << ",\"totalSeconds\":" << plan.totalSeconds
              << ",\"levelDbfs\":" << plan.levelDbfs
              << ",\"playDevice\":\"" << jesc(plan.playDevice) << "\""
              << ",\"captureDevice\":\"" << jesc(plan.captureDevice) << "\""
              << ",\"warning\":\"" << jesc(plan.warning) << "\""
              << ",\"needsConfirm\":true}";
            if (!plan.ok) rta::net::webui_set_status(400);
            return j.str();
        }
        if (rq.path.rfind("/api/roomcorr/cancel", 0) == 0) {
            s_room.cancel();
            rta::diag::diag_emit("room.cancelled",rta::diag::Stage::Room,rta::diag::find_code("room.cancelled"),
                {{"cancelled","true",rta::diag::KvKind::Bool}});
            return "{\"ok\":true,\"cancelling\":true}";
        }
        if (rq.path.rfind("/api/roomcorr/status", 0) == 0) {
            const auto snap = s_room.snapshot();
            static const char* kPhase[] = { "idle", "running", "done", "failed", "cancelled" };
            const int pi = (int)snap.phase;
            std::ostringstream j;
            j << "{\"ok\":true,\"phase\":\"" << kPhase[(pi >= 0 && pi <= 4) ? pi : 0] << "\""
              << ",\"layout\":\"" << jesc(snap.layout) << "\""
              << ",\"channelsTotal\":" << snap.channelsTotal
              << ",\"channelsDone\":" << snap.channelsDone
              << ",\"currentChannel\":\"" << jesc(snap.currentChannel) << "\""
              << ",\"error\":\"" << jesc(snap.error) << "\""
              << ",\"aborted\":" << (snap.aborted ? "true" : "false")
              << ",\"subDelaySamples\":" << snap.subDelaySamples
              << ",\"subGainDb\":" << snap.subGainDb
              << ",\"channels\":[";
            for (size_t i = 0; i < snap.channels.size(); ++i) {
                if (i) j << ",";
                const auto& c = snap.channels[i];
                j << "{\"name\":\"" << jesc(c.channelName) << "\""
                  << ",\"valid\":" << (c.valid ? "true" : "false")
                  << ",\"snrDb\":" << c.snrDb
                  << ",\"peakMs\":" << c.peakMs
                  << ",\"note\":\"" << jesc(c.note) << "\"}";
            }
            j << "],\"warnings\":[";
            for (size_t i = 0; i < snap.warnings.size(); ++i) {
                if (i) j << ",";
                j << "\"" << jesc(snap.warnings[i]) << "\"";
            }
            j << "]}";
            return j.str();
        }
        if (rq.path.rfind("/api/roomcorr/measure", 0) == 0) {
            const std::string confirm = qs("confirm");
            std::string layout = qs("layout");
            const std::string secs = qs("sec");
            const double sec = secs.empty() ? 6.0 : atof(secs.c_str());
            std::string playDev, capDev;
            const auto devs = mac_enum_devices();
            for (const auto& d : devs) if (d.isDefault) { playDev = d.name; break; }
            const auto caps = rta::platform::CoreAudioInput::enumerate_capture(false);
            if (!caps.empty()) capDev = caps[0].name;
            const auto plan = rta::dsp::room_make_plan(layout, sec, 800.0, playDev, capDev);
            std::string err;
            const bool confirmed = (confirm == "1" || confirm == "true");
            if (!s_room.start(plan, confirmed, err)) {
                rta::net::webui_set_status(confirmed ? 400 : 428);
                return std::string("{\"ok\":false,\"needsConfirm\":") +
                       (confirmed ? "false" : "true") + ",\"error\":\"" + jesc(err) + "\"}";
            }
            // 会话在线程里跑（扫频最长几十秒，不能堵住 accept）。
            auto guard = std::make_shared<BgJobGuard>();
            if (!guard->active()) {
                s_room.fail("系统退出，测量取消");
                return "{\"ok\":false,\"error\":\"系统退出中\"}";
            }
            std::thread([plan, guard]() {
                try {
                    rta::dsp::RoomTxConfig cfg;
                    cfg.rate = 48000;
                    cfg.channels = plan.chCount;
                    rta::dsp::CoreAudioRoomTransport tx(cfg);
                    rta::dsp::SweepSpec spec;
                    spec.fs = 48000;
                    spec.f0 = 40.0;
                    spec.f1 = 18000.0;
                    spec.durSec = plan.sweepSeconds;
                    rta::dsp::RoomLayout layout{};
                    layout.name = plan.layout.c_str();
                    const auto all = rta::dsp::room_layouts();
                    for (const auto& l : all)
                        if (plan.layout == (l.name ? l.name : "")) { layout = l; break; }
                    tx.cancelled = [] { return g_shutdown.load(); };
                    rta::dsp::MeasurementSession session(spec, layout, plan.levelDbfs);
                    const auto res = session.run(tx);
                    s_room.finish(res);
                    if (!tx.lastOk() && res.channels.empty())
                        s_room.fail(tx.lastError().empty() ? "测量失败" : tx.lastError());
                } catch (const std::exception& e) {
                    s_room.fail(std::string("测量异常：") + e.what());
                }
            }).detach();
            return "{\"ok\":true,\"started\":true,\"warning\":\"" + jesc(plan.warning) + "\"}";
        }
        return "{\"ok\":false,\"error\":\"unknown roomcorr api\"}";
    }

    // ---------------- 页面内自检结果落盘（1.1.4-beta10） ----------------
    // 为什么需要它：本机规则禁止自起无头浏览器，UI 判据改由**页面自己**跑（见 ui_script.h 的
    // selftestRun / selftestPaint，?selftest=1 触发）。页面跑完 POST 一份结果到这里，
    // 落成 <state>/selftest-last.json —— 这样"判据到底过没过"是可 grep 的文件证据，
    // 不依赖谁去截图，也不需要在应用外再挂一个浏览器进程。
    // 只收 POST（is_side_effect_path 已登记），body 上限沿用全局；字段只取 total/pass/fail/rows。
    // 自检**请求**端点：创建 <state>/selftest-request 标志；下一次（或正在进行的）页面加载
    // 会带上 window.__SELFTEST_AUTO=1 自动跑用例并 POST 回报，回报时删标志（一次性）。
    // 为什么要有它：旧侧栏通道会改写 URL、?selftest=1 到不了页面；ego 下参数可用，但服务端
    // 状态仍是最稳的一次性触发（不受宿主怎么传 URL 影响）。
    if (rq.path.rfind("/api/selftest/request", 0) == 0) {
        ct = "application/json; charset=utf-8";
        if (rq.method != "POST") return "{\"ok\":false,\"error\":\"只接受 POST\"}";
        const std::string flag = runtime_state_dir() + "/selftest-request";
        const std::string last = runtime_state_dir() + "/selftest-last.json";
        std::error_code ec;
        std::filesystem::remove(last, ec);       // 上一次的结果作废，避免把旧结论当新结论
        std::ofstream f(flag, std::ios::trunc);
        if (!f) return "{\"ok\":false,\"error\":\"无法写标志文件\"}";
        f << "1";
        f.close();
        return "{\"ok\":true,\"armed\":\"" + jesc(flag) + "\"}";
    }

    if (rq.path.rfind("/api/selftest/report", 0) == 0) {
        ct = "application/json; charset=utf-8";
        if (rq.method != "POST") return "{\"ok\":false,\"error\":\"只接受 POST\"}";
        if (rq.body.empty()) return "{\"ok\":false,\"error\":\"空 body\"}";
        const auto doc = rta::net::json_parse(rq.body);
        if (doc.type != rta::net::Json::Obj) return "{\"ok\":false,\"error\":\"body 不是 JSON 对象\"}";
        const std::string path = runtime_state_dir() + "/selftest-last.json";
        std::ofstream f(path, std::ios::trunc);
        if (!f) return "{\"ok\":false,\"error\":\"写入失败\"}";
        f << rq.body;
        f.close();
        // 一次性：回报即解除触发标志，避免每次刷新页面都重跑（自检会改一点视图状态）
        std::error_code ec;
        std::filesystem::remove(runtime_state_dir() + "/selftest-request", ec);
        return "{\"ok\":true,\"saved\":\"" + jesc(path) + "\"}";
    }

    // F-8: call both the analyzer and scorer; importing the header alone exposes no feature.
    if (rq.path == "/api/compare") {
        ct = "application/json; charset=utf-8";
        std::vector<std::string> files;
        if (!rq.body.empty() && rq.body.find_first_not_of(" \t\r\n") != std::string::npos &&
            rq.body[rq.body.find_first_not_of(" \t\r\n")] == '{') {
            const auto doc = rta::net::json_parse(rq.body);
            const auto& paths = doc["files"];
            for (size_t i = 0; i < paths.size(); ++i) {
                if (paths.at(i).type != rta::net::Json::Str)
                    return "{\"ok\":false,\"error\":\"files 必须为路径字符串数组\"}";
                files.push_back(paths.at(i).s());
            }
        } else {
            std::istringstream form(rq.body);
            std::string part;
            while (std::getline(form, part, '&')) {
                const size_t eq = part.find('=');
                if (eq == std::string::npos) continue;
                const std::string key = urlDecode(part.substr(0, eq));
                if (key == "file") files.push_back(urlDecode(part.substr(eq + 1)));
            }
        }
        if (files.size() < 2 || files.size() > 8)
            return "{\"ok\":false,\"error\":\"请选择 2～8 个版本\"}";
        for (const auto& file : files) {
            if (!valid_utf8(file)) return utf8_path_reject(file);
            std::error_code ec;
            if (file.find('\0') != std::string::npos || !fs::is_regular_file(fs::u8path(file), ec) || ec)
                return "{\"ok\":false,\"error\":\"对比文件不存在或不是普通文件\"}";
        }
        // Bound concurrent analysis without serializing unrelated player requests.
        static std::mutex compareMutex;
        std::unique_lock<std::mutex> lock(compareMutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            rta::net::webui_set_status(503);
            return "{\"ok\":false,\"error\":\"已有版本对比正在分析，请稍后重试\"}";
        }
        try {
            auto result = rta::analysis::compare_versions(files);
            rta::analysis::score_versions(result);
            return rta::analysis::version_compare_json(result);
        } catch (const std::exception& e) {
            return std::string("{\"ok\":false,\"error\":\"") + jesc(e.what()) + "\"}";
        }
    }

    // GET /api/anl/stats → 分析缓存/并发计数（诊断与 UI 判据用；只读）
    if (rq.path.rfind("/api/anl/stats", 0) == 0) {
        ct = "application/json; charset=utf-8";
        return std::string("{\"ok\":true,\"stats\":") + health_stats_json() + "}";
    }
    // POST/GET /api/anl/cancel → 取消当前正在跑的分析（切歌/离开单曲页；只置标志，不杀线程）
    if (rq.path.rfind("/api/anl/cancel", 0) == 0) {
        ct = "application/json; charset=utf-8";
        const bool had = health_cancel_current();
        return std::string("{\"ok\":true,\"cancelled\":") + (had ? "true" : "false") + "}";
    }
    // GET/POST /api/health?file=<绝对路径>[&force=1]  → 1.1.4 单曲页分析（缓存/并发/取消）
    // 旧的 /api/track/health 保留为同义别名（右键"音质体检"弹窗仍用它）。
    if (rq.path.rfind("/api/track/health", 0) == 0 ||
        rq.path.rfind("/api/health", 0) == 0) {
        return handle_health_analysis(rq, ct);
    }
    // GET /api/waveform?file=<绝对路径>[&bins=][&cs=][&ce=][&force=1] → U2 包2 波形峰值包络 + RMS
    // 只读：不改文件、不打开音频设备；解码串行化与取消语义同 /api/health。
    if (rq.path.rfind("/api/waveform", 0) == 0) {
        return handle_waveform_api(rq, ct);
    }

    if (rq.path.rfind("/api/lib", 0) == 0) {
        ct = "application/json; charset=utf-8";
        auto& lib = Library::instance();

        // ---- 状态查询（261025-01 一.1：扫描期间必须 <50ms 返回）----
        // 两个端点共用无锁快照（Library::snapshot()）：只读原子量 + 一次短锁读进度文本，
        // 绝不触发专辑整理、绝不排队等扫描线程持有的 mtx_。
        // /api/lib/status 是给"轮询进度"用的窄端点；/api/lib/stats 保留原字段（含 roots）。
        if (rq.path.rfind("/api/lib/status", 0) == 0) {
            const auto s = lib.snapshot();
            std::ostringstream j;
            j << "{\"ok\":true"
              << ",\"scanning\":" << (s.scanning ? "true" : "false")
              << ",\"scanned\":" << s.scanned
              << ",\"total\":" << s.total
              << ",\"tracks\":" << s.tracks
              << ",\"albums\":" << s.albums
              << ",\"lastScanMs\":" << s.lastScanMs
              << ",\"probed\":" << s.probed
              << ",\"cached\":" << s.cached
              << ",\"removed\":" << s.removed
              // 1.1.1.4：失效目录项 / 读不全的目录 / 索引是否完整（SMB 上"完成"≠"扫全了"）
              << ",\"skipped\":" << s.skipped
              << ",\"failedDirs\":" << s.failedDirs
              << ",\"complete\":" << (s.complete ? "true" : "false")
              << ",\"directoryComplete\":" << (s.directoryComplete ? "true" : "false")
              << ",\"directoryUnchanged\":" << (s.directoryUnchanged ? "true" : "false")
              << ",\"metadataPending\":" << s.metadataPending
              << ",\"probeUnreadable\":" << s.probeUnreadable
              << ",\"metadataHealthy\":" << (s.metadataHealthy ? "true" : "false")
              << ",\"msg\":\"" << jesc(s.msg) << "\"}";
            return j.str();
        }
        if (rq.path.rfind("/api/lib/stats", 0) == 0) {
            std::ostringstream j;
            const auto roots = lib.roots();
            const auto s = lib.snapshot();
            const size_t albums = (s.albums > 0 || s.scanning) ? s.albums : lib.albumCount();
            j << "{\"ok\":true,\"tracks\":" << s.tracks
              << ",\"albums\":" << albums
              << ",\"scanning\":" << (s.scanning ? "true" : "false")
              << ",\"scanned\":" << s.scanned
              << ",\"total\":" << s.total
              << ",\"scanThreads\":" << lib.scanThreads()
              << ",\"lastScanMs\":" << s.lastScanMs
              << ",\"probed\":" << s.probed
              << ",\"cached\":" << s.cached
              << ",\"removed\":" << s.removed
              << ",\"skipped\":" << s.skipped
              << ",\"failedDirs\":" << s.failedDirs
              << ",\"complete\":" << (s.complete ? "true" : "false")
              << ",\"directoryComplete\":" << (s.directoryComplete ? "true" : "false")
              << ",\"directoryUnchanged\":" << (s.directoryUnchanged ? "true" : "false")
              << ",\"metadataPending\":" << s.metadataPending
              << ",\"probeUnreadable\":" << s.probeUnreadable
              << ",\"metadataHealthy\":" << (s.metadataHealthy ? "true" : "false")
              << ",\"msg\":\"" << jesc(s.msg) << "\",\"roots\":[";
            for (size_t i = 0; i < roots.size(); ++i) { if (i) j << ","; j << "\"" << jesc(roots[i]) << "\""; }
            j << "]}";
            return j.str();
        }
        if (rq.path.rfind("/api/lib/scan", 0) == 0 || rq.path.rfind("/api/rescan", 0) == 0) {
            const bool full = rq.body.find("full=1") != std::string::npos || rq.path.rfind("/api/rescan", 0) == 0;
            static std::atomic<int> s_scanSeq{0};
            const std::string lg = "LIBSCAN req #" + std::to_string(s_scanSeq.fetch_add(1) + 1) +
                     std::string(" full=") + (full ? "1" : "0");
            play_log(lg);
            dlog(lg);
            // 1.1.1.4：把"有没有真的启动"如实回给前端（旧实现无论是否在扫都回 ok:true）
            const bool started = lib.startScan(full);
            if (!started) return "{\"ok\":true,\"started\":false,\"reason\":\"already-scanning\"}";
            return "{\"ok\":true,\"started\":true}";
        }
        // ---- 清理（261025-01 一.3：删掉的文件的记录必须能清掉）----
        if (rq.path.rfind("/api/lib/prune", 0) == 0) {
            const auto r = lib.pruneMissing();
            dlog("LIBSCAN prune removed=" + std::to_string(r.removed) + " tracks=" + std::to_string(r.tracks));
            return "{\"ok\":true,\"removed\":" + std::to_string(r.removed) +
                   ",\"tracks\":" + std::to_string(r.tracks) + "}";
        }
        if (rq.path.rfind("/api/lib/remove", 0) == 0) {
            std::string p;
            size_t q = rq.path.find("?path=");
            if (q == std::string::npos) q = rq.path.find("&path=");
            if (q != std::string::npos) {
                p = rq.path.substr(q + 6);
                const size_t amp = p.find('&');
                if (amp != std::string::npos) p = p.substr(0, amp);
                p = urlDecode(p);
            }
            if (p.empty()) {
                // 也接受表单体 path=<dir>（POST 时更稳，避免超长 URL）
                std::istringstream is(rq.body);
                std::string tok;
                while (std::getline(is, tok, (char)38)) {
                    const size_t e = tok.find((char)61);
                    if (e == std::string::npos) continue;
                    if (urlDecode(tok.substr(0, e)) == "path") p = urlDecode(tok.substr(e + 1));
                }
            }
            if (p.empty()) return "{\"ok\":false,\"error\":\"未指定 path\"}";
            if (!valid_utf8(p)) return utf8_path_reject(p);
            const auto r = lib.removeUnder(p);
            dlog("LIBSCAN remove path=" + p + " removed=" + std::to_string(r.removed) +
                 " tracks=" + std::to_string(r.tracks));
            return "{\"ok\":true,\"removed\":" + std::to_string(r.removed) +
                   ",\"tracks\":" + std::to_string(r.tracks) + "}";
        }
        if (rq.path.rfind("/api/lib/roots", 0) == 0) {
            std::string add, rem;
            std::istringstream is(rq.body);
            std::string tok;
            while (std::getline(is, tok, (char)38)) {
                const size_t e = tok.find((char)61);
                if (e == std::string::npos) continue;
                const std::string kk = urlDecode(tok.substr(0, e));
                const std::string vv = urlDecode(tok.substr(e + 1));
                if (kk == "add") add = vv;
                else if (kk == "remove") rem = vv;
            }
            // 2026-10-26：addRoot 失败的原因不再一律说「目录不存在」。
            //   addRootEx 现在会因「非绝对路径 / 编码非 UTF-8 / 路径无法解析」而拒，
            //   把它们统统回成「目录不存在」会把用户引向错误的排查方向（本 BUG 就是这么被藏住的）。
            //   直接回传 ar.why，让前端 toast 出真正的原因。
            if (!add.empty()) {
                const auto ar = lib.addRootEx(add);
                if (!ar.ok) {
                    return "{\"ok\":false,\"error\":\"" + jesc(ar.why) + "\"}";
                }
            }
            // 反馈 #3「扫描记录不可消除」：移除库根必须连带清掉该目录（含子目录）扫出来的曲目，
            // 否则歌还留在列表里、点了播放就失败。removedTracks 让前端能如实告诉用户清掉了几首。
            int removedTracks = 0;
            bool removedRoot = false;
            if (!rem.empty()) {
                const int n = lib.removeRootEx(rem);
                removedRoot = (n >= 0);
                removedTracks = (n > 0) ? n : 0;
                if (!removedRoot) removedTracks = 0;
            }
            std::ostringstream j;
            j << "{\"ok\":true,\"removedRoot\":" << (removedRoot ? "true" : "false")
              << ",\"removedTracks\":" << removedTracks
              << ",\"tracks\":" << lib.trackCount() << "}";
            return j.str();
        }
        // 反馈 #4「目录删不掉」：真删磁盘目录，与「从库中移除」是两件不同的事（前者不碰磁盘）。
        // 安全约束全在 Library 里（库根之下 / 不是库根本身 / 拒绝符号链接），
        // 这里只负责参数校验与把「统计」如实回给前端做二次确认的落地校验。
        // ⚠️ 路由顺序：/api/lib/rmdirinfo 必须以 /api/lib/rmdir 为**前缀**匹配到，
        //    所以 rmdirinfo 的判定必须写在 rmdir 之前（否则永远走不进统计分支）。
        auto parse_dir_body = [&](const std::string& body) -> std::string {
            std::string dir;
            std::istringstream is(body);
            std::string tok;
            while (std::getline(is, tok, (char)38)) {
                const size_t e = tok.find((char)61);
                if (e == std::string::npos) continue;
                const std::string kk = urlDecode(tok.substr(0, e));
                const std::string vv = urlDecode(tok.substr(e + 1));
                if (kk == "dir") dir = vv;
            }
            return dir;
        };
        // 只统计、不删除：给前端二次确认弹窗提供「将删除 N 个文件」的真实数字。
        if (rq.path.rfind("/api/lib/rmdirinfo", 0) == 0) {
            const std::string dir = parse_dir_body(rq.body);
            if (dir.empty()) return "{\"ok\":false,\"error\":\"缺少 dir 参数\"}";
            if (!valid_utf8(dir)) return utf8_path_reject(dir);
            int files = 0, dirs = 0;
            std::string err;
            if (!lib.scanDirForRemoval(dir, files, dirs, err))
                return "{\"ok\":false,\"error\":\"" + jesc(err) + "\"}";
            std::ostringstream j;
            j << "{\"ok\":true,\"dir\":\"" << jesc(dir) << "\""
              << ",\"files\":" << files << ",\"dirs\":" << dirs << "}";
            return j.str();
        }
        if (rq.path.rfind("/api/lib/rmdir", 0) == 0) {
            const std::string dir = parse_dir_body(rq.body);
            if (dir.empty()) return "{\"ok\":false,\"error\":\"缺少 dir 参数\"}";
            if (!valid_utf8(dir)) return utf8_path_reject(dir);   // F1：下面就是 fs 操作
            int files = 0, dirs = 0;
            std::string err;
            if (!lib.removeDirFromDisk(dir, files, dirs, err))
                return "{\"ok\":false,\"error\":\"" + jesc(err) + "\"}";
            // 目录已经从磁盘消失 ⟹ 索引里对应的曲目必须同时清掉，否则又是 #3 那个「点了播放就失败」。
            const int purged = lib.purgeTracksUnder(dir);
            std::ostringstream j;
            j << "{\"ok\":true,\"dir\":\"" << jesc(dir) << "\""
              << ",\"files\":" << files << ",\"dirs\":" << dirs
              << ",\"removedTracks\":" << purged
              << ",\"tracks\":" << lib.trackCount() << "}";
            return j.str();
        }
        // 注意：/api/lib/albums 必须在 /api/lib/album 之前判断（后者是前者的前缀）
        if (rq.path.rfind("/api/lib/albums", 0) == 0) {
            std::string q;
            const size_t p = rq.path.find("?q=");
            if (p != std::string::npos) q = urlDecode(rq.path.substr(p + 3));
            std::string ql = q;
            for (auto& c : ql) c = (char)std::tolower((unsigned char)c);
            const auto albums = lib.albums();
            std::ostringstream j;
            j << "{\"ok\":true,\"q\":\"" << jesc(q) << "\",\"albums\":[";
            bool first = true;
            for (const auto& a : albums) {
                if (!ql.empty()) {
                    std::string hay = a.name + " " + a.artist;
                    for (auto& c : hay) c = (char)std::tolower((unsigned char)c);
                    if (hay.find(ql) == std::string::npos) continue;
                }
                if (!first) j << ",";
                first = false;
                rta::net::LibTrack t0;
                int sr = 0, bits = 0;
                if (!a.idx.empty() && lib.trackAt(a.idx[0], t0)) { sr = t0.sampleRate; bits = t0.bits; }
                j << "{\"k\":\"" << a.key << "\",\"name\":\"" << jesc(a.name)
                  << "\",\"artist\":\"" << jesc(a.artist) << "\",\"year\":" << a.year
                  << ",\"n\":" << a.nTracks << ",\"dur\":" << a.duration
                  << ",\"sr\":" << sr << ",\"bits\":" << bits
                  // cvSrc（2026-10-26）：embed = 库里已有图（内嵌流/同目录封面文件）；
                  // net = 磁盘 covercache 有网图；none = 都没有（前端显示首字母占位）。
                  // cvUrl 只在有网图时给 —— 与 GET /api/lib/cover?k= 完全同一条路径。
                  // ★ 只算一次 cover_src_of：它内部是一次 stat，列表端点会走 N 张专辑，
                  //   同一行里连调 3 次就是 3N 次 stat（本库 1502 张 ⟹ 4506 次）。
                  //   这正是「封面页慢」这一类问题的形态，别为了少写一行把它引回来。
                  ;
                const std::string csrc = cover_src_of(a.key, a.hasCover);
                j << ",\"cv\":" << ((a.hasCover || csrc == "net") ? "true" : "false")
                  << ",\"cvSrc\":\"" << csrc << "\"";
                if (csrc == "net")
                    j << ",\"cvUrl\":\"/api/lib/cover?k=" << a.key << "\"";
                j << "}";
            }
            j << "]}";
            return j.str();
        }
        if (rq.path.rfind("/api/lib/album", 0) == 0) {
            std::string key;
            const size_t p = rq.path.find("?k=");
            if (p != std::string::npos) key = urlDecode(rq.path.substr(p + 3));
            rta::net::LibAlbum a;
            if (!lib.album(key, a)) return "{\"ok\":false,\"error\":\"专辑不存在\"}";
            std::ostringstream j;
            // cvSrc/cvUrl 与 /api/lib/albums 同一口径（见那里注释）
            const std::string csrc = cover_src_of(a.key, a.hasCover);
            j << "{\"ok\":true,\"k\":\"" << a.key << "\",\"name\":\"" << jesc(a.name)
              << "\",\"artist\":\"" << jesc(a.artist) << "\",\"year\":" << a.year
              << ",\"dur\":" << a.duration
              << ",\"cv\":" << ((a.hasCover || csrc == "net") ? "true" : "false")
              << ",\"cvSrc\":\"" << csrc << "\"";
            if (csrc == "net") j << ",\"cvUrl\":\"/api/lib/cover?k=" << a.key << "\"";
            j << ",\"tracks\":[";
            for (size_t i = 0; i < a.idx.size(); ++i) {
                rta::net::LibTrack t;
                if (!lib.trackAt(a.idx[i], t)) continue;
                if (i) j << ",";
                // ---- CUE 分轨字段（2026-10-25）----
                // cs/ce = 本曲在整轨文件里的起止秒（与 /api/play 的 cue_start/cue_end 同一口径）；
                // 非 cue 曲目一律 -1（前端判 >=0 才带参数，负向对照"整首播"就靠这一档）。
                // 为什么不复用 dur：cue 虚拟曲目的 dur 已经是"本轨时长"，但播放侧还需要**起点**，
                // 只给时长等于少了一半信息（起点 4s 还是 8s 决定听到的是哪一首）。
                double cs = -1.0, ce = -1.0;
                const bool isCue = lib_track_cue_sec(t, cs, ce);
                j << "{\"i\":" << i << ",\"n\":" << t.trackNo << ",\"d\":" << t.discNo
                  << ",\"title\":\"" << jesc(t.title) << "\",\"artist\":\"" << jesc(t.artist)
                  << "\",\"dur\":" << t.duration << ",\"sr\":" << t.sampleRate
                  << ",\"bits\":" << t.bits << ",\"ch\":" << t.channels
                  << ",\"codec\":\"" << jesc(t.codec) << "\",\"path\":\"" << jesc(t.path) << "\""
                  << ",\"cs\":" << (isCue ? cs : -1.0)
                  << ",\"ce\":" << (isCue ? ce : -1.0) << "}";
            }
            j << "]}";
            return j.str();
        }
        if (rq.path.rfind("/api/lib/search", 0) == 0) {
            // 搜索（2026-10-25 修用户 bug #6「列表只显示 300」）：
            //   旧版把上限硬编码成 300 —— 库里命中再多也只返回前 300 条，用户看到的就是
            //   "搜索列表只有 300 首"，且没有任何字段告诉他还有多少。
            //   现在：?limit= 可调（默认 300，上限 5000，非法值回落默认），并新增 "total"
            //   报告真实命中总数，前端才能显示"共 N 条 / 已显示 M 条"。
            // 取参数到 '&' 为止：旧代码 q 用 substr 一路吃到结尾，?q=a&limit=1000 会把
            // "&limit=1000" 当成关键词的一部分（那样 limit 永远拿不到）。
            auto qs_val = [&](const char* key) -> std::string {
                const std::string pat = std::string(key) + "=";
                size_t p = rq.path.find("?" + pat);
                if (p == std::string::npos) p = rq.path.find("&" + pat);
                if (p == std::string::npos) return std::string();
                p += 1 + pat.size();
                const size_t e = rq.path.find('&', p);
                return urlDecode(rq.path.substr(p, e == std::string::npos ? std::string::npos : e - p));
            };
            const std::string q = qs_val("q");
            size_t limit = 300;
            {
                const std::string ls = qs_val("limit");
                if (!ls.empty()) {
                    bool digits = true;
                    for (char ch : ls) if (ch < '0' || ch > '9') { digits = false; break; }
                    const long long v = digits ? atoll(ls.c_str()) : 0;
                    if (digits && v >= 1) limit = (v > 5000) ? 5000 : (size_t)v;
                    // 非数字 / 0 / 越界一律保持默认 300（绝不因为一个坏参数把整个列表变空）
                }
            }
            const auto hits = lib.search(q, limit);
            // total = 真实命中总数。lib.search 的 limit 只是截断，拿总数只能再扫一遍
            // （12000 首线性扫两次可接受）；hits 没打满 limit 时它就是总数，省掉第二次扫描。
            size_t total = hits.size();
            if (hits.size() >= limit) total = lib.search(q, (size_t)-1).size();
            std::ostringstream j;
            j << "{\"ok\":true,\"q\":\"" << jesc(q) << "\",\"n\":" << hits.size()
              << ",\"limit\":" << limit << ",\"total\":" << total << ",\"tracks\":[";
            // 用 first 而不是循环下标：trackAt 失败被 continue 跳过时，下标判断会在开头多吐一个逗号
            bool firstHit = true;
            for (size_t i = 0; i < hits.size(); ++i) {
                rta::net::LibTrack t;
                if (!lib.trackAt(hits[i], t)) continue;
                if (!firstHit) j << ",";
                firstHit = false;
                j << "{\"title\":\"" << jesc(t.title) << "\",\"artist\":\"" << jesc(t.artist)
                  << "\",\"album\":\"" << jesc(t.album) << "\",\"dur\":" << t.duration
                  << ",\"sr\":" << t.sampleRate << ",\"bits\":" << t.bits
                  << ",\"year\":" << t.year
                  << ",\"path\":\"" << jesc(t.path) << "\"}";
            }
            j << "]}";
            return j.str();
        }
        // ---- 封面预热进度（只读；见文件中部「专辑封面在线抓取」注释）----
        // 必须排在 /api/lib/cover 之前：后者是前者的前缀（同一类路由顺序坑见 /api/lib/albums）。
        if (rq.path.rfind("/api/lib/cover/progress", 0) == 0) {
            std::shared_ptr<CoverBg> bg;
            {
                std::lock_guard<std::mutex> lk(g_cover_bg_mtx);
                bg = g_cover_bg;
            }
            int hit = 0, miss = 0, fail = 0, total = 0;
            bool running = false;
            std::string last;
            if (bg) {
                hit  = bg->hit.load();
                miss = bg->miss.load();
                fail = bg->fail.load();
                total = (int)bg->jobs.size();
                running = bg->running.load();
                std::lock_guard<std::mutex> lk(bg->lastMtx);
                last = bg->last;
            }
            std::ostringstream j;
            j << "{\"ok\":true,\"running\":" << (running ? "true" : "false")
              << ",\"done\":" << (hit + miss + fail)
              << ",\"total\":" << total
              << ",\"hit\":" << hit
              << ",\"miss\":" << miss
              << ",\"fail\":" << fail
              << ",\"lastName\":\"" << jesc(last) << "\"}";
            return j.str();
        }
        // ---- 封面预热（POST；副作用端点，见 kNeedPost）----
        // 立刻返回，网络/下载全在后台 2 线程（见文件中部「专辑封面在线抓取」注释）。
        if (rq.path.rfind("/api/lib/cover/prefetch", 0) == 0) {
            std::string rawK;
            const size_t q = rq.path.find("?k=");
            if (q != std::string::npos) rawK = urlDecode(rq.path.substr(q + 3));
            if (rawK.empty()) {   // 也接受表单体 k=<键,键>
                const size_t f = rq.body.find("k=");
                if (f != std::string::npos) {
                    std::string v = rq.body.substr(f + 2);
                    const size_t amp = v.find('&');
                    if (amp != std::string::npos) v = v.substr(0, amp);
                    rawK = urlDecode(v);
                }
            }
            const std::vector<std::string> keys = rta::cover::cover_parse_keys(rawK);
            const auto jobs = cover_build_queue(keys);      // 只读库 + stat，不发网络
            const size_t total = jobs.size();
            const bool started = cover_bg_start(std::move(jobs));
            // 2026-10-27（E-4 真修法）：`running` 必须回答「**现在**后台到底有没有活」，
            // 而不是「这一次调用有没有启动成功」。
            // 旧语义 `started?"true":"false"` 的后果：任务由别处（上一页 / 上一次进库页）启动时，
            // 本次回 running=false ⟹ 前端据此 return ⟹ 没人轮询 /api/lib/cover/progress
            // ⟹ 抓完不重绘，用户看到「服务端已有图、界面仍首字母占位」。
            // 改成读真实活跃度后，前端用同一个字段就能覆盖三种情形：
            //   · 本次启动成功 → 后台在跑 → true
            //   · 上一轮还在跑 → 后台在跑 → true（旧代码这里错报 false ← 就是本 BUG）
            //   · 上一轮刚结束 → 后台空闲 → false（此时确实不该显示进度）
            // 注意：queued 语义**不变**（仍是「本次真的排进队列的张数」），别把两者混为一谈。
            const bool bgActive = g_cover_active.load() != 0;
            play_log("COVERBG prefetch queued=" + std::to_string(started ? total : 0) +
                     " candidates=" + std::to_string(total) +
                     " running=" + (bgActive ? "1" : "0") +
                     " source=" + (keys.empty() ? "library" : "keys"));
            std::ostringstream j;
            j << "{\"ok\":true,\"queued\":" << (started ? total : 0)
              << ",\"candidates\":" << total
              << ",\"running\":" << (bgActive ? "true" : "false") << "}";
            return j.str();
        }
        // ---- 人工指定封面（POST；副作用端点）----
        // 为什么需要它：同人自出版专辑在网易/QQ/iTunes 全都查不到、文件里也没有图，
        // 程序再怎么抓也抓不到 —— 这类只能由用户挑一张图。落盘到 covercache（**不改动音乐文件**）。
        // 契约：POST /api/lib/cover/set?k=<专辑键>，body = 图片原始字节（jpg/png/webp/gif），≤24MB。
        if (rq.path.rfind("/api/lib/cover/set", 0) == 0) {
            std::string key;
            const size_t qp = rq.path.find("?k=");
            if (qp != std::string::npos) key = urlDecode(rq.path.substr(qp + 3));
            std::string kk;
            for (char c : key) if (std::isxdigit((unsigned char)c)) kk.push_back((char)std::tolower((unsigned char)c));
            // 专辑键必须是平台生成的 16 位十六进制（fnv_hex 的长度）：这样什么都没有的垃圾输入
            // （例如 k=..\..\windows\win.ini 里恰好含 hex 字符 "d"）不会莫名其妙写出一张 d.jpg。
            if (!rta::cover::cover_key_is_strict_hex16(kk))
                return "{\"ok\":false,\"error\":\"专辑键非法（应为 16 位十六进制）\"}";
            if (rq.body.size() < 1024) return "{\"ok\":false,\"error\":\"图片太小（<1KB）\"}";
            if (rq.body.size() > rta::cover::kCoverMaxBytes) return "{\"ok\":false,\"error\":\"图片超过 24MB\"}";
            const std::vector<unsigned char> body(rq.body.begin(), rq.body.end());
            if (!rta::cover::cover_looks_like_image(body))
                return "{\"ok\":false,\"error\":\"不是可识别的图片（jpg/png/webp/gif）\"}";
            const std::string werr = cover_write_atomic(kk, body, true);
            if (!werr.empty()) return "{\"ok\":false,\"error\":\"" + jesc(werr) + "\"}";
            play_log("COVERSET k=" + kk + " bytes=" + std::to_string((long long)rq.body.size()));
            return std::string("{\"ok\":true,\"k\":\"") + kk + "\",\"bytes\":" + std::to_string((long long)rq.body.size()) + "}";
        }
        // ---- 一张封面（只读；**零网络**，见文件中部「专辑封面在线抓取」注释）----
        if (rq.path.rfind("/api/lib/cover", 0) == 0) {
            std::string key;
            const size_t p = rq.path.find("?k=");
            if (p != std::string::npos) key = urlDecode(rq.path.substr(p + 3));
            const auto t0 = std::chrono::steady_clock::now();
            std::vector<unsigned char> bytes;
            std::string mime = "image/jpeg";
            const char* src = "none";
            bool busy = false;
            bool thumb = false;          // 1.1.4-beta9：本响应是不是 512px 磁盘缩略图（证据字段）
            std::string localSource;
            // 1.1.4-beta9（用户反馈「封面图片的加载依然非常慢」）：专辑网格卡片只有 ~152px，
            // 旧实现每次都发内嵌原图（用户缓存 538 张：均值 1.1 MB / p90 2.5 MB / 最大 19.6 MB），
            // WebKit 每张都要完整下载 + 全尺寸解码。现在按**完整图源文件**的 stat token 缓存
            // 512px JPEG 缩略图：图源变了（.part→rename 原子替换）token 必变，绝不发旧缩略图。
            const std::string thumbSrcManual = rta::cover::cover_paths_in(cover_manual_dir(), key).jpg;
            const std::string thumbSrcNet    = rta::cover::cover_paths_in(cover_cache_dir(), key).jpg;
            const std::string thumbSrcEmbed  = rta::net::local_cover::root() + "/" + key + ".img";
            // token 带 source 种类前缀：manual/net/embed 的缩略图共用 thumb/<key>.jpg 一个命名
            // 空间，若只比较 mtime+size，极端情况下跨来源碰撞会把另一来源的图当命中发出去。
            auto thumb_token = [](const std::string& srcPath, const char* kind, std::string& token) -> bool {
                std::string raw;
                if (!rta::net::local_cover::source_stamp(srcPath, raw)) return false;
                token = std::string(kind) + ":" + raw;
                return true;
            };
            auto serve_thumb = [&](const std::string& srcPath, const char* kind) -> bool {
                if (key.empty()) return false;
                std::string token;
                if (!thumb_token(srcPath, kind, token)) return false;
                rta::net::local_cover::ThumbEntry th;
                if (!rta::net::local_cover::read_thumb(key, token, th)) return false;
                bytes = std::move(th.bytes);
                mime = th.mime.empty() ? "image/jpeg" : th.mime;
                thumb = true;
                return true;
            };
            // 缩略图缺失/过期时用已解析出的完整字节现场生成并落盘；失败就照旧发原图
            // —— 缩略图只是加速层，任何失败都不能让封面消失。
            auto make_thumb_now = [&](const std::string& srcPath, const char* kind) -> bool {
                if (key.empty() || bytes.empty()) return false;
                std::string token;
                if (!thumb_token(srcPath, kind, token)) return false;
                std::vector<unsigned char> jpeg;
                if (!rta::net::local_cover::make_thumb(bytes, jpeg)) return false;
                if (!rta::net::local_cover::write_thumb(key, token, jpeg)) return false;
                bytes = std::move(jpeg);
                mime = "image/jpeg";
                thumb = true;
                return true;
            };
            // 人工选择永久优先，且与在线/内嵌命名空间隔离。
            if (serve_thumb(thumbSrcManual, "manual")) {
                src = "manual";
            } else if (cover_read_manual(key, bytes)) {
                src = "manual";
                mime = cover_mime_of(bytes);
                make_thumb_now(thumbSrcManual, "manual");
            } else {
                // hasCover=0 不启动抽图；本地缓存查验在 albumCover 内且早于并发闸门。
                // 指纹校验每次都做（不缓存——local_cover 的既有用例要求 mtime/大小/同目录
                // 换图立刻失效），缩略图只按下发字节降本，不改变失效语义。
                rta::net::LibAlbum a;
                const bool hasEmbedded = !key.empty() && lib.album(key, a) && a.hasCover;
                if (hasEmbedded && lib.albumCover(key, bytes, mime, &localSource, &busy) && !bytes.empty()) {
                    src = localSource.c_str();
                    // 先读磁盘缩略图；只有缺失/过期才用刚取到的完整字节现做并落盘。
                    // （旧写法只 make 不读：每张内嵌封面都在重复解码+编码 10-25 ms。）
                    if (!serve_thumb(thumbSrcEmbed, "embed")) make_thumb_now(thumbSrcEmbed, "embed");
                } else {
                    bytes.clear();
                    mime = "image/jpeg";
                    if (serve_thumb(thumbSrcNet, "net")) {
                        src = "net";
                    } else if (cover_read_cached(key, bytes)) {
                        src = "net"; mime = cover_mime_of(bytes);
                        make_thumb_now(thumbSrcNet, "net");
                    } else if (busy) src = "busy";
                }
            }
            const double ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - t0).count();
            // 日志节流：专辑页一次渲染就会打上百次这个端点（原生 App 的 scheme 通道还会因
            // WKWebView 自定义 scheme 不缓存而反复请求）⟹ 每张都写日志等于给播放日志灌噪声 +
            // 给每个请求加一次文件 I/O。规则：本进程前 60 次全记（排查"谁 404 / 走哪条路"够用），
            // 之后只记 ≥5 ms 的慢请求。
            static std::atomic<int> s_coverGetSeq{0};
            const int seq = s_coverGetSeq.fetch_add(1);
            if (seq < 60 || ms >= 5.0) {
                char msbuf[24];
                std::snprintf(msbuf, sizeof(msbuf), "%.2f", ms);
                play_log(std::string("COVERGET n=") + std::to_string(seq + 1) + " k=" + key + " src=" + src +
                         " thumb=" + (thumb ? "1" : "0") +
                         " bytes=" + std::to_string(bytes.size()) + " ms=" + msbuf);
            }
            if (std::string(src) == "busy") {
                ct = "application/json; charset=utf-8";
                rta::net::webui_set_status(503);
                return "{\"ok\":false,\"busy\":true,\"error\":\"cover_busy\"}";
            }
            if (std::string(src) == "none") {
                ct = "image/jpeg";
                rta::net::webui_set_status(404);
                // 2026-11-08（beta7 #3）：负结果（含 .none 负缓存）绝不能被浏览器长缓存，
                // 否则后续在线补图/人工设图都会被旧 404 挡住；短缓存也够挡住翻页抖动。
                rta::net::webui_set_cache_control("no-store");
                return std::string();          // 404 + 空 body：<img onerror> 露回首字母
            }
            ct = mime;
            // 2026-11-08（beta7 #3 封面翻页闪白）：成功结果长缓存。
            //   * manual  = 用户手工设的图（同一 URL 会被 /api/lib/cover/set 覆盖）⟹ 必须每次复核，
            //               否则"设置后立刻可见"会回归（用 no-cache 而不是 no-store：仍走本地缓存校验）。
            //   * embed/net = 内嵌图/在线抓取正缓存，字节不可变（新图走 .part→rename 原子替换）⟹ immutable。
            rta::net::webui_set_cache_control(std::string(src) == "manual"
                ? "no-cache, max-age=0, must-revalidate"
                : "public, max-age=31536000, immutable");
            return std::string(bytes.begin(), bytes.end());
        }
        // 播放整张专辑（?k=专辑键&i=起始曲序），队列被换成这张专辑
        if (rq.path.rfind("/api/lib/play", 0) == 0) {
            // L-2：播放路径才吃 conf 兜底（前端未传的键用用户在设置页保存的值）。
            const std::string form = request_form_params(rq);
            std::set<std::string> seenKeys;
            PlayParams p = apply_conf_defaults_for_play(parseForm(form, &seenKeys), seenKeys);
            if (p.cueStartInvalid || p.cueEndInvalid)
                return "{\"ok\":false,\"error\":\"cue_start/cue_end/cs/ce 参数非法\"}";
            if (p.cueStart < 0.0 && p.cueEnd >= 0.0)
                return "{\"ok\":false,\"error\":\"cue_end/ce 需要同时提供 cue_start/cs（只给终点没有意义）\"}";
            if (p.cueStart >= 0.0 && p.cueEnd >= 0.0 && p.cueEnd <= p.cueStart)
                return "{\"ok\":false,\"error\":\"cue_start/cue_end/cs/ce 区间非法\"}";
            if (!p.file.empty() && !valid_utf8(p.file))
                return utf8_path_reject(p.file);
            std::string key;
            size_t start = 0;
            {
                std::istringstream is(form);
                std::string tok;
                while (std::getline(is, tok, (char)38)) {
                    const size_t e = tok.find((char)61);
                    if (e == std::string::npos) continue;
                    const std::string kk = urlDecode(tok.substr(0, e));
                    const std::string vv = urlDecode(tok.substr(e + 1));
                    if (kk == "k") key = vv;
                    else if (kk == "i") {
                        size_t parsedStart = 0;
                        start = (!vv.empty() && parse_size_strict(vv, parsedStart)) ? parsedStart : 0;
                    }
                }
            }
            rta::net::LibAlbum a;
            if (!lib.album(key, a)) return "{\"ok\":false,\"error\":\"专辑不存在\"}";
            // 队列项带上每首的 CUE 区间：这张专辑是"整轨 + cue"时，N 首的 path 完全相同，
            // 只有区间能区分。不带区间的旧实现 ⟹ 整张专辑每一首都从文件头开播。
            std::vector<QItem> items;
            for (size_t ix : a.idx) {
                rta::net::LibTrack t;
                if (!lib.trackAt(ix, t)) continue;
                double cs = -1.0, ce = -1.0;
                const bool isCue = lib_track_cue_sec(t, cs, ce);
                items.emplace_back(t.path, isCue ? cs : -1.0, isCue ? ce : -1.0);
            }
            if (items.empty()) return "{\"ok\":false,\"error\":\"专辑为空\"}";
            if (start >= items.size()) start = 0;
            if (!p.file.empty() && p.file != items[start].path)
                return "{\"ok\":false,\"error\":\"file 参数与专辑指定曲目不一致\"}";
            // 可选 cue_start/cue_end 或 cs/ce（前端点某一轨时显式带上）：覆盖起始曲目的区间。
            // 用途是"前端与库必须说同一句话"：库读不出区间（例如索引来自旧版）时，前端仍能播对。
            if (p.cueStart >= 0.0) {
                items[start].cs = p.cueStart;
                items[start].ce = p.cueEnd;
            }
            {
                std::lock_guard<std::mutex> lk(g_q.mtx);
                g_q.sqPending = false;
                g_q.sqPendingIndex = 0;
                g_q.sortBase.clear();
                if (g_q.shuffle_of()) {
                    g_q.base = items;
                    if (start < items.size() && start != 0) std::swap(items[0], items[start]);
                    if (items.size() > 2) std::shuffle(items.begin() + 1, items.end(), queue_rng());
                    g_q.items = items;
                    start = 0;
                    g_q.index = 0;
                } else {
                    g_q.base.clear();
                    g_q.items = items;
                    g_q.index = start;
                }
            }
            p.file = items[start].path;
            p.cueStart = items[start].cs;
            p.cueEnd = items[start].ce;
            queue_save();
            params_store(p);
            // 2026-10-30 真机 bug（用户实测 B1）：「投放 A 后再点 B 切不过去，界面卡在 A」。
            //   根因就在这一处：本入口曾经**无视 backend=upnp**，无条件启动本地管线 ——
            //   make_sink("upnp") 返回 NullSink ⟹ 本地线程静默空转（解码但不发声），
            //   而 A 的投放会话仍在跑、g_upnpPlayer 仍为 true ⟹ /api/status 的 current 继续
            //   取自 castSt.sourceFile（= A），前端 tick 认为 current 没变 ⟹ 单曲页/底栏永久停在 A。
            //   实测证据（用户 2026-10-30 12:47 会话日志）：/api/lib/play 之后出现
            //   START+PLAY+RENDER_STOP（本地管线），而 /api/cast/state 的 sourceFile 始终是 A。
            // 修法：与 /api/play、/api/skip 对齐 —— backend=upnp 一律走投放会话（先 stop 旧会话，
            //   由 upnp_start_track 内部完成），本地线程一律不起。
            if (p.backend == "upnp") {
                const QItem& tgt = items[start];
                // 与 /api/play 同一口径：渲染器只能播整个文件，CUE 分轨在这里如实拒绝，
                // 绝不悄悄从头播整轨（铁律 3）。
                if (tgt.cs >= 0.0)
                    return "{\"ok\":false,\"error\":\"UPnP 投放不支持 CUE 分轨（渲染器只能播整个文件），请切到本地后端\"}";
                g_upnpQueueActive.store(false);
                g_upnpPlayer.store(false);
                ps.stopJoin();                 // 若之前是本地播放或旧投放推进线程，先停（协作式，绝不 force-kill）
                std::string err;
                if (!upnp_start_track(p, tgt.path, err)) {
                    upnp_mark_player_state(tgt.path, false, err, p.upnpDev);
                    ps.playing.store(false);
                    ps.paused.store(false);
                    g_upnpQueueActive.store(false);
                    g_upnpPlayer.store(false);
                    return std::string("{\"ok\":false,\"error\":\"") + jesc(err) + "\"}";
                }
                g_upnpPlayer.store(true);
                g_upnpQueueActive.store(true);
                upnp_note_started(tgt.path, p.upnpDev);
                ps.outRate = 0;
                ps.outBits = 0;
                ps.played.store(0);
                ps.total.store(0);
                ps.paused.store(false);
                ps.playing.store(true);
                ps.restart([p, start, rid=rta::diag::current_rid()] { rta::diag::ScopedRid diagRid(rid); upnp_queue_thread(p, start); });
                play_log("CAST_SWITCH reason=lib-play file=" + tgt.path);
                return "{\"ok\":true,\"upnp\":true,\"count\":" + std::to_string(items.size()) +
                       ",\"index\":" + std::to_string(start) + "}";
            }
            g_upnpQueueActive.store(false);
            g_upnpPlayer.store(false);
            // 停旧线程 + join + 起新线程 = 一次原子操作（并发点播放不再撞 thread 赋值 terminate）
            ps.stopJoin();
            if (rta::net::CastManager::instance().get_state().running) {
                rta::net::CastManager::instance().stop();
                play_log("CAST_STOP reason=lib-play-switch-to-local");
            }
            ps.playing.store(true);
            ps.restart([p, start] { return queue_thread(p, start); });
            { std::lock_guard<std::mutex> lk(ps.mtx); ps.error.clear(); ps.current = items[start].path; }
            ps.played.store(0);
            ps.total.store(0);
            return "{\"ok\":true,\"count\":" + std::to_string(items.size()) + "}";
        }
        // 整张专辑加入队列（不打断当前播放）
        if (rq.path.rfind("/api/lib/enqueue", 0) == 0) {
            std::string key;
            const size_t p = rq.path.find("?k=");
            if (p != std::string::npos) key = urlDecode(rq.path.substr(p + 3));
            rta::net::LibAlbum a;
            if (!lib.album(key, a)) return "{\"ok\":false,\"error\":\"专辑不存在\"}";
            size_t cnt = 0;
            {
                std::lock_guard<std::mutex> lk(g_q.mtx);
                g_q.sqPending = false;
                g_q.sqPendingIndex = 0;
                size_t added = 0;
                for (size_t ix : a.idx) {
                    rta::net::LibTrack t;
                    if (!lib.trackAt(ix, t)) continue;
                    double cs = -1.0, ce = -1.0;
                    const bool isCue = lib_track_cue_sec(t, cs, ce);
                    const QItem qit(t.path, isCue ? cs : -1.0, isCue ? ce : -1.0);
                    g_q.items.push_back(qit);
                    if (!g_q.base.empty()) g_q.base.push_back(qit);
                    ++added;
                }
                if (added > 0) g_q.sortBase.clear();
                cnt = g_q.items.size();
            }
            queue_save();
            return "{\"ok\":true,\"count\":" + std::to_string(cnt) + "}";
        }
        return "{\"ok\":false,\"error\":\"unknown lib api\"}";
    }

    // ---------------- 歌词取词（sidecar → 内嵌标签 → MetaStore）----------------
    // /api/lyrics 与 /api/lyrics/ai 共用同一条取词路径：两份实现迟早不一致
    // （上游正因为不想复制这段，才让前端把解析好的行 POST 上来；本分支原生 UI 走 lines，
    //   但 file / text 两种入参仍要能取到同一份歌词）。
    auto lyrics_text_from_file = [&](const std::string& file, std::string& text, std::string& src) {
        // 1) 同名 .lrc（或同目录唯一的 .lrc）
        {
            std::error_code ec;
            fs::path p = fs::u8path(file);
            std::vector<fs::path> cands;
            fs::path lrc = p; lrc.replace_extension(".lrc");
            if (fs::exists(lrc, ec)) cands.push_back(lrc);
            fs::path LRC = p; LRC.replace_extension(".LRC");
            if (fs::exists(LRC, ec)) cands.push_back(LRC);
            if (cands.empty()) {
                int cnt = 0;
                for (auto& e : fs::directory_iterator(p.parent_path(), ec)) {
                    std::string ext = pathToUtf8(e.path().extension());
                    for (auto& c : ext) c = (char)std::tolower((unsigned char)c);
                    if (ext == ".lrc") { cands.push_back(e.path()); ++cnt; }
                }
                if (cnt != 1) cands.clear();          // 有多个就不知道配哪个了
            }
            for (auto& c : cands) {
                std::ifstream f(c, std::ios::binary);
                if (!f) continue;
                std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                if (s.size() > 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) s.erase(0, 3);
                // UTF-8 校验；失败则按 GBK 转（中文 LRC 大量是 GBK）
                bool utf8 = true;
                for (size_t i = 0; i < s.size(); ) {
                    const unsigned char c0 = (unsigned char)s[i];
                    int n = c0 < 0x80 ? 0 : ((c0 >> 5) == 6 ? 1 : ((c0 >> 4) == 14 ? 2 : ((c0 >> 3) == 30 ? 3 : -1)));
                    if (n < 0) { utf8 = false; break; }
                    for (int k = 1; k <= n; ++k) if (i + k >= s.size() || ((unsigned char)s[i + k] >> 6) != 2) { utf8 = false; break; }
                    if (!utf8) break;
                    i += (size_t)n + 1;
                }
                // POSIX：GBK(936) 歌词转码未移植；非 UTF-8 内容按原样返回（POSIX 文件生态默认 UTF-8）
                (void)utf8;
                text.swap(s); src = "sidecar"; break;
            }
        }
        // 2) 内嵌歌词标签：FLAC/MP3/M4A 在 format_tags，OGG/Opus 在 stream_tags；
        //    标签名有 LYRICS / UNSYNCEDLYRICS / USLT / SYLT / LRC 等多种写法。
        if (text.empty()) {
            const std::string ffprobe = find_tool("ffprobe");
            if (!ffprobe.empty()) {
                std::string out;
                const std::wstring cmd = L"\"" + widen(ffprobe) +
                    L"\" -v error -show_entries format_tags:stream_tags -of json \"" + widen(file) + L"\"";
                if (run_hidden(cmd, &out) == 0 && !out.empty()) {
                    const rta::net::Json j = rta::net::JsonParser(out).parse();
                    std::string best; bool bestTimed = false;
                    auto consider = [&](const rta::net::Json& tags) {
                        for (const auto& kv : tags.obj) {
                            std::string k = kv.first;
                            for (auto& c : k) c = (char)std::tolower((unsigned char)c);
                            if (k.find("lyric") == std::string::npos && k.find("uslt") == std::string::npos &&
                                k.find("sylt") == std::string::npos && k.find("unsync") == std::string::npos &&
                                k.find("lrc") == std::string::npos) continue;
                            if (kv.second.type != rta::net::Json::Str || kv.second.str.empty()) continue;
                            const std::string& v = kv.second.str;
                            const bool timed = v.find('[') != std::string::npos && v.find(':') != std::string::npos;
                            // 优先"带时间轴"的歌词；否则取最长的一段（有些文件同时有纯文本+时间轴）
                            if (best.empty() || (timed && !bestTimed) ||
                                (timed == bestTimed && v.size() > best.size())) {
                                best = v; bestTimed = timed;
                            }
                        }
                    };
                    consider(j["format"]["tags"]);
                    for (size_t i = 0; i < j["streams"].size(); ++i)
                        consider(j["streams"].at(i)["tags"]);
                    if (!best.empty()) { text = best; src = "embedded"; }
                }
            }
        }
        // 3) MetaStore 补全歌词兜底(P1):前两路都空才查;原文样输出(src="meta:<来源>")
        if (text.empty()) {
            rta::meta::TrackMeta tm;
            if (rta::meta::MetaStore::instance().load(file, tm, true)) {
                const auto it = tm.fields.find("lyrics");
                if (it != tm.fields.end() && !it->second.value.empty()) {
                    text = it->second.value;
                    src = "meta:" + (it->second.source.empty() ? std::string("unknown")
                                                               : it->second.source);
                }
            }
        }
    };


    // ---------------- 歌词 AI：翻译 / 音译 / 假名 / 繁体（移植上游 v3.3.11 lyrics_ai.h） ----------------
    // POST /api/lyrics/ai（表单参数；body 与 query 都认，便于原生 UI 与 curl 两种用法）：
    //   task    translate（默认）| translit | furigana | trad；也接受上游的 kind 键名
    //   lang    目标语言码（translate 必填，其余任务忽略）
    //   srclang 源语言码（可选；进提示词与缓存 key）
    //   file    音频路径：取词路径与 GET /api/lyrics 完全同一条
    //   text    已取到的歌词正文（LRC 或纯文本）：[mm:ss.xx] 前缀原样保留，只换文本
    //   lines   JSON 字符串数组（上游契约：前端已解析好行、时间轴留在前端）
    // 返回：{"ok":true,"fromCache":bool,"task":"…","lang":"…","tokens":N,"lines":[…]}
    //       file / text 模式另给 "text":"<整段拼回>"（前端可以直接替换整段歌词）
    // 失败：HTTP 400 + {"ok":false,"code":"lyrics_ai.xxx","error":"人话"}（码见 meta/lyrics_ai.h）
    //
    // 为什么由这里切块而不是让前端切：单次调用 max_tokens 上限 8000，一首 40+ 行歌词
    // 必须分块；且任何一块失败都要整体失败（绝不拼接半首歌）。
    if (rq.path.rfind("/api/lyrics/ai", 0) == 0) {
        ct = "application/json; charset=utf-8";
        auto ai_fail = [&](const std::string& code, const std::string& msg) {
            rta::net::webui_set_status(400);
            return std::string("{\"ok\":false,\"code\":\"") + code + "\",\"error\":\"" + jesc(msg) + "\"}";
        };
        auto ai_arg = [&](const char* key) -> std::string {
            const std::string k(key);
            std::istringstream is(rq.body);
            std::string tok;
            while (std::getline(is, tok, '&')) {
                const size_t eq = tok.find('=');
                if (eq == std::string::npos) continue;
                if (urlDecode(tok.substr(0, eq)) != k) continue;
                return urlDecode(tok.substr(eq + 1));
            }
            const size_t qp = rq.path.find('?');
            if (qp != std::string::npos) {
                std::istringstream qs(rq.path.substr(qp + 1));
                std::string q;
                while (std::getline(qs, q, '&')) {
                    const size_t eq = q.find('=');
                    if (eq == std::string::npos) continue;
                    if (urlDecode(q.substr(0, eq)) != k) continue;
                    return urlDecode(q.substr(eq + 1));
                }
            }
            return std::string();
        };

        std::string taskS = ai_arg("task");
        if (taskS.empty()) taskS = ai_arg("kind");            // 上游键名兼容
        rta::meta::LyricsAiTask task = rta::meta::LyricsAiTask::Translate;
        if (!rta::meta::lyrics_ai_parse_task(taskS, task))
            return ai_fail("lyrics_ai.bad_task", "task 非法（translate / translit / furigana / trad）");
        const std::string lang = rta::meta::lyrics_ai_norm_lang(ai_arg("lang"));
        const std::string srcLang = rta::meta::lyrics_ai_norm_lang(ai_arg("srclang"));
        if (task == rta::meta::LyricsAiTask::Translate && lang.empty())
            return ai_fail(rta::meta::kLyricsAiErrNoLang, "翻译任务缺少目标语言（lang）");

        // 三种入参统一成「前缀 + 正文」的行模型：时间轴行与非时间轴行的处理完全一样，
        // 行数守恒也只在这一层计（按"时间轴行"数）。
        std::vector<rta::meta::LyricsAiLrcLine> parts;
        const std::string linesJson = ai_arg("lines");
        const std::string textArg = ai_arg("text");
        const std::string fileArg = ai_arg("file");
        if (!linesJson.empty()) {
            const rta::net::Json lj = rta::net::json_parse(linesJson);
            if (lj.type != rta::net::Json::Arr)
                return ai_fail("lyrics_ai.bad_request", "lines 必须是 JSON 字符串数组");
            for (size_t i = 0; i < lj.size(); ++i) {
                if (lj.at(i).type != rta::net::Json::Str)
                    return ai_fail("lyrics_ai.bad_request", "lines[" + std::to_string(i) + "] 不是字符串");
                rta::meta::LyricsAiLrcLine p;
                p.text = lj.at(i).str;
                parts.push_back(p);
            }
        } else if (!textArg.empty()) {
            if (!valid_utf8(textArg)) return utf8_path_reject(textArg);
            parts = rta::meta::lyrics_ai_split_lrc(textArg);
        } else if (!fileArg.empty()) {
            if (!valid_utf8(fileArg)) return utf8_path_reject(fileArg);
            std::string lrc, src;
            lyrics_text_from_file(fileArg, lrc, src);
            if (lrc.empty())
                return ai_fail("lyrics_ai.no_lyrics", "这首曲目没有取到歌词（同名 .lrc / 内嵌标签 / 本地库都空）");
            parts = rta::meta::lyrics_ai_split_lrc(lrc);
        } else {
            return ai_fail("lyrics_ai.bad_request", "需要 file / text / lines 之一");
        }

        // 只把非空正文行送模型（空行 / 纯元信息行原样保留，回来按原下标贴回）。
        std::vector<std::string> payload;
        payload.reserve(parts.size());
        for (const auto& p : parts) {
            if (!rta::meta::llm_trim(p.text).empty()) payload.push_back(p.text);
        }
        if (payload.empty()) {   // 纯间奏 / 空歌词：没有要处理的内容，不值得花一次调用
            std::ostringstream oe;
            oe << "{\"ok\":true,\"fromCache\":false,\"task\":\""
               << jesc(rta::meta::lyrics_ai_task_tag(task)) << "\",\"lang\":\"" << jesc(lang)
               << "\",\"tokens\":0,\"lines\":[";
            for (size_t i = 0; i < parts.size(); ++i) {
                if (i) oe << ',';
                oe << '"' << jesc(parts[i].prefix + parts[i].text) << '"';
            }
            oe << "]}";
            return oe.str();
        }
        if (payload.size() > 1200)
            return ai_fail("lyrics_ai.bad_request", "歌词行数过多（上限 1200 行）：请先裁剪再重试");

        const rta::meta::LlmConfig cfg = rta::meta::llm_config_load(llm_conf_path());
        // 缓存目录跟随本项目既有的运行期状态目录约定（与 covercache / artistcache 同一层），
        // 空目录/写失败都不影响本次结果（见 lyrics_cache_save）。
        const std::string cacheDir = path_in_exe_dir("lyrics-cache");
        const rta::meta::LyricsAiResult r =
            rta::meta::lyrics_ai_process_all(cfg, task, payload, srcLang, lang, cacheDir);
        if (!r.ok) {
            play_log("LYRICS_AI_FAIL task=" + rta::meta::lyrics_ai_task_tag(task) + " lang=" + lang +
                     " lines=" + std::to_string(payload.size()) + " code=" + r.code + " err=" + r.error);
            return ai_fail(r.code.empty() ? std::string("lyrics_ai.error") : r.code, r.error);
        }
        const std::vector<std::string> joined = rta::meta::lyrics_ai_apply_lrc(parts, r.lines);
        if (joined.empty())
            return ai_fail(rta::meta::kLyricsAiErrLineMismatch,
                           "回填行数与原文不符：为避免界面错行，本次结果丢弃");

        std::ostringstream oj;
        oj << "{\"ok\":true,\"fromCache\":" << (r.fromCache ? "true" : "false")
           << ",\"task\":\"" << jesc(rta::meta::lyrics_ai_task_tag(task)) << "\""
           << ",\"lang\":\"" << jesc(lang) << "\""
           << ",\"tokens\":" << r.tokens
           << ",\"lines\":[";
        for (size_t i = 0; i < joined.size(); ++i) {
            if (i) oj << ',';
            oj << '"' << jesc(joined[i]) << '"';
        }
        oj << "]";
        if (!textArg.empty() || !fileArg.empty()) {
            std::string whole;
            for (size_t i = 0; i < joined.size(); ++i) {
                if (i) whole += '\n';
                whole += joined[i];
            }
            oj << ",\"text\":\"" << jesc(whole) << "\"";
        }
        oj << "}";
        play_log("LYRICS_AI task=" + rta::meta::lyrics_ai_task_tag(task) + " lang=" + lang +
                 " lines=" + std::to_string(joined.size()) + " tokens=" + std::to_string(r.tokens) +
                 (r.fromCache ? " cache=hit" : " cache=miss"));
        return oj.str();
    }

    // ---------------- 歌词 ----------------
    if (rq.path.rfind("/api/lyrics", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::string file;
        const size_t q = rq.path.find("?file=");
        if (q != std::string::npos) file = urlDecode(rq.path.substr(q + 6));
        if (file.empty()) return "{\"ok\":false,\"error\":\"未指定文件\"}";
        if (!valid_utf8(file)) return utf8_path_reject(file);   // F1：本端点下方就是 fs::u8path
        std::string text, src;
        lyrics_text_from_file(file, text, src);
        std::ostringstream j;
        j << "{\"ok\":" << (text.empty() ? "false" : "true")
          << ",\"src\":\"" << src << "\",\"lrc\":\"" << jesc(text) << "\"}";
        return j.str();
    }

    // ---------------- 具名保存队列 /api/sq（用户 261026-08 #6）----------------
    //   POST /api/sq/save?name=X        把**当前队列**存成具名队列（同名覆盖）
    //   GET  /api/sq/list               {"queues":[{name,n}]}
    //   POST /api/sq/rename?from=A&to=B 改名（目标已存在则拒绝）
    //   POST /api/sq/delete?name=X      删除
    //   POST /api/sq/play?name=X&i=0    装进当前队列（前端随后 /api/play 起播第一首）
    if (rq.path.rfind("/api/sq", 0) == 0) {
        ct = "application/json; charset=utf-8";
        sq_load_if_needed();
        auto sqp = [&](const char* key) -> std::string {
            const size_t qp = rq.path.find('?');
            if (qp != std::string::npos) {
                std::istringstream qs(rq.path.substr(qp + 1));
                std::string q;
                while (std::getline(qs, q, '&')) {
                    const size_t eq = q.find('=');
                    if (eq == std::string::npos) continue;
                    if (urlDecode(q.substr(0, eq)) == key) return urlDecode(q.substr(eq + 1));
                }
            }
            std::istringstream is(rq.body);
            std::string tok;
            while (std::getline(is, tok, '&')) {
                const size_t eq = tok.find('=');
                if (eq == std::string::npos) continue;
                if (urlDecode(tok.substr(0, eq)) == key) return urlDecode(tok.substr(eq + 1));
            }
            return std::string();
        };

        auto sqName = [](std::string n) {
            // 非法名字必须拒绝，不能删掉字符后意外覆盖另一个合法歌单。
            if (!valid_utf8(n) || n.size() > 60 || n.find("..") != std::string::npos ||
                n.find_first_of("/\\\r\n\t") != std::string::npos ||
                n.find('\0') != std::string::npos) return std::string();
            std::string o;
            for (char c : n) {
                if (c == '\n' || c == '\r' || c == '\t' || c == '/' || c == '\\') continue;
                o.push_back(c);
            }
            while (!o.empty() && o.front() == ' ') o.erase(o.begin());
            while (!o.empty() && o.back() == ' ') o.pop_back();
            while (true) {
                size_t pos = o.find("..");
                if (pos == std::string::npos) break;
                o.erase(pos, 2);
            }
            while (!o.empty() && o.front() == ' ') o.erase(o.begin());
            while (!o.empty() && o.back() == ' ') o.pop_back();
            if (o.size() > 60) {
                size_t cut = 60;
                while (cut > 0 && ((unsigned char)o[cut] & 0xC0) == 0x80) --cut;
                o.resize(cut);
            }
            return o;
        };

        if (rq.path.rfind("/api/sq/list", 0) == 0) {
            std::ostringstream j;
            j << "{\"ok\":true,\"queues\":[";
            {
                std::lock_guard<std::mutex> lk(g_sqMu);
                bool first = true;
                for (const auto& q : g_sqList) {
                    if (!first) j << ",";
                    first = false;
                    j << "{\"name\":\"" << jesc(q.name) << "\",\"n\":" << q.items.size() << "}";
                }
            }
            j << "]}";
            return j.str();
        }
        if (rq.path.rfind("/api/sq/info", 0) == 0) {
            const std::string name = sqName(sqp("name"));
            std::vector<QItem> items;
            {
                std::lock_guard<std::mutex> lk(g_sqMu);
                bool found = false;
                for (const auto& q : g_sqList) if (q.name == name) { items = q.items; found = true; break; }
                if (!found) return "{\"ok\":false,\"error\":\"队列不存在\"}";
            }
            std::ostringstream j;
            j << "{\"ok\":true,\"name\":\"" << jesc(name) << "\",\"items\":[";
            for (size_t i = 0; i < items.size(); ++i) {
                if (i) j << ",";
                j << "{\"file\":\"" << jesc(items[i].path) << "\",\"cs\":" << items[i].cs
                  << ",\"ce\":" << items[i].ce << "}";
            }
            j << "]}";
            return j.str();
        }
        if (rq.path.rfind("/api/sq/add", 0) == 0) {
            const std::string name = sqName(sqp("name"));
            if (name.empty()) return "{\"ok\":false,\"error\":\"缺少歌单名字\"}";
            const std::string file = sqp("file");
            const std::string csS  = sqp("cs");
            const std::string ceS  = sqp("ce");

            double cs = -1.0;
            double ce = -1.0;
            auto parseCue = [](const std::string& text, double& out) {
                if (text.empty()) return true;
                try {
                    size_t used = 0;
                    out = std::stod(text, &used);
                    return used == text.size() && std::isfinite(out) && (out >= 0 || out == -1);
                } catch (...) { return false; }
            };
            if (!valid_utf8(file) || file.find_first_of("\r\n\t") != std::string::npos ||
                file.find('\0') != std::string::npos)
                return "{\"ok\":false,\"error\":\"非法曲目路径\"}";
            if (!parseCue(csS, cs) || !parseCue(ceS, ce) ||
                (ce >= 0 && (cs < 0 || ce <= cs)))
                return "{\"ok\":false,\"error\":\"非法 CUE 区间\"}";

            size_t count = 0;
            bool saved = false;
            bool dup = false;
            {
                std::lock_guard<std::mutex> lk(g_sqMu);
                SavedQueue* target = nullptr;
                for (auto& q : g_sqList) {
                    if (q.name == name) { target = &q; break; }
                }
                if (!target) {
                    g_sqList.push_back(SavedQueue{name, {}});
                    target = &g_sqList.back();
                }

                if (!file.empty()) {
                    QItem item(file, cs, ce);
                    for (const auto& it : target->items) {
                        if (it.same(item)) { dup = true; break; }
                    }
                    if (dup) {
                        return "{\"ok\":false,\"duplicate\":true,\"error\":\"已在歌单中\"}";
                    }
                    target->items.push_back(std::move(item));
                }
                count = target->items.size();
                saved = sq_save_locked();
            }

            std::ostringstream j;
            j << "{\"ok\":" << (saved ? "true" : "false")
              << ",\"name\":\"" << jesc(name) << "\",\"count\":" << count;
            if (!saved) j << ",\"error\":\"写入磁盘失败\"";
            j << "}";
            return j.str();
        }
        if (rq.path.rfind("/api/sq/save", 0) == 0) {
            const std::string name = sqName(sqp("name"));
            if (name.empty()) return "{\"ok\":false,\"error\":\"缺少队列名字\"}";
            std::vector<QItem> items;
            { std::lock_guard<std::mutex> lk(g_q.mtx); items = g_q.items; }
            if (items.empty()) return "{\"ok\":false,\"error\":\"当前队列是空的，没有可保存的内容\"}";
            size_t count = 0;
            bool saved = false;
            {
                std::lock_guard<std::mutex> lk(g_sqMu);
                bool replaced = false;
                for (auto& q : g_sqList) {
                    if (q.name == name) { q.items = items; replaced = true; break; }
                }
                if (!replaced) g_sqList.push_back(SavedQueue{name, items});
                count = items.size();
                saved = sq_save_locked();
            }
            std::ostringstream j;
            j << "{\"ok\":" << (saved ? "true" : "false") << ",\"name\":\"" << jesc(name)
              << "\",\"count\":" << count;
            if (!saved) j << ",\"error\":\"队列已生效但写入磁盘失败（目录不可写？），重启后可能丢失\"";
            j << "}";
            return j.str();
        }
        if (rq.path.rfind("/api/sq/rename", 0) == 0) {
            const std::string from = sqName(sqp("from"));
            const std::string to   = sqName(sqp("to"));
            if (from.empty() || to.empty()) return "{\"ok\":false,\"error\":\"缺少 from/to 参数\"}";
            bool found = false, dup = false, saved = false;
            {
                std::lock_guard<std::mutex> lk(g_sqMu);
                for (const auto& q : g_sqList) {
                    if (q.name == from) found = true;
                    else if (q.name == to) dup = true;
                }
                if (found && !dup && from != to) {
                    for (auto& q : g_sqList) if (q.name == from) { q.name = to; break; }
                    saved = sq_save_locked();
                } else if (found && from == to) {
                    saved = true;
                }
            }
            if (!found) return "{\"ok\":false,\"error\":\"队列不存在\"}";
            if (dup && from != to) return "{\"ok\":false,\"error\":\"同名队列已存在\"}";
            std::ostringstream j;
            j << "{\"ok\":" << (saved ? "true" : "false") << ",\"from\":\"" << jesc(from)
              << "\",\"to\":\"" << jesc(to) << "\"";
            if (!saved) j << ",\"error\":\"写入磁盘失败\"";
            j << "}";
            return j.str();
        }
        if (rq.path.rfind("/api/sq/delete", 0) == 0) {
            const std::string name = sqName(sqp("name"));
            if (name.empty()) return "{\"ok\":false,\"error\":\"缺少 name 参数\"}";
            bool found = false, saved = false;
            {
                std::lock_guard<std::mutex> lk(g_sqMu);
                for (size_t i = 0; i < g_sqList.size(); ++i) {
                    if (g_sqList[i].name != name) continue;
                    g_sqList.erase(g_sqList.begin() + (long long)i);
                    found = true;
                    break;
                }
                if (found) saved = sq_save_locked();
            }
            if (!found) return "{\"ok\":false,\"error\":\"队列不存在\"}";
            return std::string("{\"ok\":") + (saved ? "true" : "false") + ",\"name\":\"" + jesc(name) + "\"}";
        }
        if (rq.path.rfind("/api/sq/play", 0) == 0) {
            const std::string name = sqName(sqp("name"));
            const std::string idxS = sqp("i");
            std::vector<QItem> items;
            {
                std::lock_guard<std::mutex> lk(g_sqMu);
                bool found = false;
                for (const auto& q : g_sqList) if (q.name == name) { items = q.items; found = true; break; }
                if (!found) return "{\"ok\":false,\"error\":\"队列不存在\"}";
            }
            if (items.empty()) return "{\"ok\":false,\"error\":\"这个队列是空的\"}";
            size_t idx = 0;
            if (!idxS.empty() && !parse_size_strict(idxS, idx)) idx = 0;
            if (idx >= items.size()) idx = 0;
            size_t cnt = 0;
            {
                std::lock_guard<std::mutex> lk(g_q.mtx);
                g_q.items = std::move(items);
                g_q.index = idx;
                g_q.sqPending = true;
                g_q.sqPendingIndex = idx;
                if (g_q.shuffle_of()) g_q.base = g_q.items;
                else g_q.base.clear();
                g_q.sortBase.clear();
                cnt = g_q.items.size();
            }
            queue_save();
            std::ostringstream j;
            j << "{\"ok\":true,\"name\":\"" << jesc(name) << "\",\"count\":" << cnt
              << ",\"index\":" << idx << "}";
            return j.str();
        }
        return "{\"ok\":false,\"error\":\"未知的 /api/sq 子端点\"}";
    }

    // ---------------- 播放列表 ----------------
    // 注意：不能写成 rfind("/api/pl",0)，否则 /api/play 会被这里截走（本轮真踩到）
    if (rq.path.rfind("/api/pl/", 0) == 0 || rq.path == "/api/pl") {
        ct = "application/json; charset=utf-8";
        auto plDir = [] { return fs::u8path(path_in_exe_dir("playlists")); };
        std::error_code ec;
        fs::create_directories(plDir(), ec);

        auto cleanName = [](std::string name) {
            while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) name.erase(name.begin());
            while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
            if (name.empty()) name = "未命名播放列表";
            for (auto& c : name)
                if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' ||
                    c == '<' || c == '>' || c == '|' || c == '\n' || c == '\r' || c == '\t') c = '_';
            while (true) {
                size_t p = name.find("..");
                if (p == std::string::npos) break;
                name.replace(p, 2, "__");
            }
            if (name.size() > 80) {
                size_t cut = 80;
                while (cut > 0 && ((unsigned char)name[cut] & 0xC0) == 0x80) --cut;
                name.resize(cut);
            }
            return name;
        };

        auto qparam = [&](const char* key) -> std::string {
            const size_t qp = rq.path.find('?');
            if (qp != std::string::npos) {
                std::istringstream qs(rq.path.substr(qp + 1));
                std::string tok;
                while (std::getline(qs, tok, '&')) {
                    const size_t eq = tok.find('=');
                    if (eq == std::string::npos) continue;
                    if (urlDecode(tok.substr(0, eq)) == key) return urlDecode(tok.substr(eq + 1));
                }
            }
            std::istringstream is(rq.body);
            std::string tok;
            while (std::getline(is, tok, '&')) {
                const size_t eq = tok.find('=');
                if (eq == std::string::npos) continue;
                if (urlDecode(tok.substr(0, eq)) == key) return urlDecode(tok.substr(eq + 1));
            }
            return std::string();
        };

        auto isPl = [&](const char* sub) {
            const std::string base = std::string("/api/pl/") + sub;
            if (rq.path == base) return true;
            return rq.path.rfind(base + "?", 0) == 0;
        };

        auto plFile = [&](const std::string& name) { return plDir() / fs::u8path(name + ".m3u8"); };

        auto loadList = [&](const std::string& name, std::vector<QItem>& out) -> bool {
            std::ifstream f(plFile(name), std::ios::binary);
            if (!f) return false;
            out.clear();
            std::string line;
            double pendCs = -1.0, pendCe = -1.0;
            while (std::getline(f, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                if (line.rfind("#RTA-CUE ", 0) == 0) {
                    const char* s = line.c_str() + 9;
                    char* e2 = nullptr;
                    pendCs = std::strtod(s, &e2);
                    pendCe = (e2 && *e2) ? std::strtod(e2, nullptr) : -1.0;
                    continue;
                }
                if (line[0] == '#') continue;
                out.push_back(QItem(line, pendCs, pendCe));
                pendCs = -1.0; pendCe = -1.0;
            }
            return true;
        };

        auto saveList = [&](const std::string& name, const std::vector<QItem>& items) -> bool {
            std::ofstream f(plFile(name), std::ios::binary | std::ios::trunc);
            if (!f) return false;
            f << "#EXTM3U\n";
            for (const auto& it : items) {
                if (it.isCue()) {
                    char cb[96];
                    std::snprintf(cb, sizeof(cb), "#RTA-CUE %.6f %.6f\n", it.cs, it.ce);
                    f << cb;
                }
                f << it.path << "\n";
            }
            f.flush();
            return f.good();
        };

        if (isPl("save")) {
            const std::string name = cleanName(qparam("name"));
            std::vector<QItem> items;
            { std::lock_guard<std::mutex> lk(g_q.mtx); items = g_q.items; }
            if (!saveList(name, items)) return "{\"ok\":false,\"error\":\"写文件失败\"}";
            return "{\"ok\":true,\"name\":\"" + jesc(name) + "\",\"count\":" +
                   std::to_string(items.size()) + "}";
        }
        if (isPl("create")) {
            const std::string name = cleanName(qparam("name"));
            std::error_code ec2;
            const bool exists = fs::exists(plFile(name), ec2);
            if (!exists && !saveList(name, {})) return "{\"ok\":false,\"error\":\"写文件失败\"}";
            return std::string("{\"ok\":true,\"name\":\"") + jesc(name) +
                   "\",\"existed\":" + (exists ? "true" : "false") + ",\"count\":0}";
        }
        if (isPl("rename")) {
            const std::string from = cleanName(qparam("from"));
            const std::string to   = cleanName(qparam("to"));
            std::error_code ec2;
            if (!fs::exists(plFile(from), ec2)) return "{\"ok\":false,\"error\":\"播放列表不存在\"}";
            if (from != to && fs::exists(plFile(to), ec2)) return "{\"ok\":false,\"error\":\"目标名字已存在\"}";
            if (from != to) {
                fs::rename(plFile(from), plFile(to), ec2);
                if (ec2) return "{\"ok\":false,\"error\":\"改名失败\"}";
            }
            return "{\"ok\":true,\"from\":\"" + jesc(from) + "\",\"to\":\"" + jesc(to) + "\"}";
        }
        if (isPl("add")) {
            const std::string name = cleanName(qparam("name"));
            const std::string file = qparam("file");
            if (file.empty()) return "{\"ok\":false,\"error\":\"缺少 file 参数\"}";
            if (!valid_utf8(file)) return utf8_path_reject(file);
            const std::string csS = qparam("cue_start");
            const std::string ceS = qparam("cue_end");
            QItem it(file, csS.empty() ? -1.0 : std::atof(csS.c_str()),
                           ceS.empty() ? -1.0 : std::atof(ceS.c_str()));
            std::vector<QItem> items;
            loadList(name, items);
            items.push_back(it);
            if (!saveList(name, items)) return "{\"ok\":false,\"error\":\"写文件失败\"}";
            return "{\"ok\":true,\"name\":\"" + jesc(name) + "\",\"count\":" +
                   std::to_string(items.size()) + "}";
        }
        if (isPl("addmany")) {
            const std::string name = cleanName(qparam("name"));
            const std::string files = qparam("files");
            if (files.empty()) return "{\"ok\":false,\"error\":\"缺少 files 参数\"}";
            std::vector<QItem> items;
            loadList(name, items);
            size_t added = 0;
            {
                std::istringstream ls(files);
                std::string line;
                while (std::getline(ls, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (line.empty()) continue;
                    items.push_back(item_from_line(line));
                    ++added;
                }
            }
            if (!saveList(name, items)) return "{\"ok\":false,\"error\":\"写文件失败\"}";
            return "{\"ok\":true,\"name\":\"" + jesc(name) + "\",\"added\":" + std::to_string(added) +
                   ",\"count\":" + std::to_string(items.size()) + "}";
        }
        if (isPl("remove")) {
            const std::string name = cleanName(qparam("name"));
            const std::string idxS = qparam("i");
            if (idxS.empty()) return "{\"ok\":false,\"error\":\"缺少 i 参数\"}";
            const size_t idx = (size_t)std::max(0, atoi(idxS.c_str()));
            std::vector<QItem> items;
            if (!loadList(name, items)) return "{\"ok\":false,\"error\":\"播放列表不存在\"}";
            if (idx >= items.size()) return "{\"ok\":false,\"error\":\"下标越界\"}";
            items.erase(items.begin() + (long long)idx);
            if (!saveList(name, items)) return "{\"ok\":false,\"error\":\"写文件失败\"}";
            return "{\"ok\":true,\"name\":\"" + jesc(name) + "\",\"count\":" +
                   std::to_string(items.size()) + "}";
        }
        if (isPl("load")) {
            const std::string name = cleanName(qparam("name"));
            std::vector<QItem> items;
            if (!loadList(name, items)) return "{\"ok\":false,\"error\":\"播放列表不存在\"}";
            {
                std::lock_guard<std::mutex> lk(g_q.mtx);
                g_q.items = items;
                g_q.index = 0;
                g_q.sqPending = false;
                g_q.sqPendingIndex = 0;
                if (g_q.shuffle_of()) g_q.base = g_q.items;
                else g_q.base.clear();
                g_q.sortBase.clear();
            }
            queue_save();
            return "{\"ok\":true,\"name\":\"" + jesc(name) + "\",\"count\":" +
                   std::to_string(items.size()) + "}";
        }
        if (isPl("delete")) {
            const std::string raw = qparam("name");
            if (raw.empty()) return "{\"ok\":false,\"error\":\"缺少 name 参数\"}";
            const std::string name = cleanName(raw);
            std::error_code ec3;
            if (!fs::exists(plFile(name), ec3)) return "{\"ok\":false,\"error\":\"播放列表不存在\"}";
            fs::remove(plFile(name), ec3);
            return std::string("{\"ok\":") + (ec3 ? "false" : "true") + ",\"name\":\"" + jesc(name) + "\"}";
        }
        if (isPl("info")) {
            const std::string raw = qparam("name");
            if (raw.empty()) return "{\"ok\":false,\"error\":\"缺少 name 参数\"}";
            const std::string name = cleanName(raw);
            std::vector<QItem> items;
            if (!loadList(name, items)) return "{\"ok\":false,\"error\":\"播放列表不存在\"}";
            std::ostringstream j;
            j << "{\"ok\":true,\"name\":\"" << jesc(name) << "\",\"items\":[";
            for (size_t i = 0; i < items.size(); ++i) {
                if (i) j << ",";
                j << "{\"file\":\"" << jesc(items[i].path) << "\",\"cs\":" << items[i].cs
                  << ",\"ce\":" << items[i].ce << "}";
            }
            j << "]}";
            return j.str();
        }
        // 列表
        std::ostringstream j;
        j << "{\"ok\":true,\"lists\":[";
        bool first = true;
        for (auto& e : fs::directory_iterator(plDir(), ec)) {
            std::string ext = e.path().extension().string();
            for (auto& c : ext) c = (char)std::tolower((unsigned char)c);
            if (ext != ".m3u8") continue;
            std::string name = e.path().stem().string();
            int n = 0;
            { std::ifstream f(e.path()); std::string l; while (std::getline(f, l)) if (!l.empty() && l[0] != '#') ++n; }
            if (!first) j << ",";
            first = false;
            j << "{\"name\":\"" << jesc(name) << "\",\"n\":" << n << "}";
        }
        j << "]}";
        return j.str();
    }

    // ⚠️ 顺序关键（2026-10-27 R-4 实测踩到）：/api/playmode 以 "/api/play" 开头，
    // 后端用 rfind(prefix,0)==0 做前缀匹配 ⟹ playmode 分支**必须排在 /api/play 之前**，
    // 否则请求会掉进 /api/play 的 "未指定文件" 分支（diagzip 当年同款坑）。
    // ---- 播放模式：单一真相源（R-4，2026-10-27）----
    // GET  /api/playmode            → {"ok":true,"mode":N,"name":"顺序|列表循环|单曲循环|随机"}
    // POST /api/playmode?mode=N     → 设置（body 或查询串皆可）
    if (rq.path.rfind("/api/playmode", 0) == 0) {
        ct = "application/json; charset=utf-8";
        static const char* kNames[] = { "顺序", "列表循环", "单曲循环", "随机" };
        int want = -1;
        {
            const size_t q = rq.path.find("?mode=");
            if (q != std::string::npos) want = atoi(rq.path.c_str() + q + 6);
        }
        if (want < 0) {   // mode is not a playback sampling-rate parameter.
            std::istringstream form(rq.body);
            std::string part;
            while (std::getline(form, part, '&')) {
                const size_t eq = part.find('=');
                if (eq == std::string::npos || urlDecode(part.substr(0, eq)) != "mode") continue;
                const std::string value = urlDecode(part.substr(eq + 1));
                if (!value.empty() && value.find_first_not_of("0123456789") == std::string::npos)
                    want = (value.size() <= 2) ? atoi(value.c_str()) : 99;
            }
        }
        if (rq.method == "POST" && want >= 0) {
            if (want > 3) want = 0;
            {
                std::lock_guard<std::mutex> lk(g_q.mtx);
                queue_set_mode_locked(want);
            }
            queue_save();
        }
        int cur = 0;
        { std::lock_guard<std::mutex> lk(g_q.mtx); cur = g_q.mode; }
        return std::string("{\"ok\":true,\"mode\":") + std::to_string(cur) +
               ",\"name\":\"" + kNames[(cur >= 0 && cur <= 3) ? cur : 0] + "\"}";
    }

    if (rq.path.rfind("/api/play", 0) == 0) {
        ct = "application/json; charset=utf-8";
        // L-2：播放路径才吃 conf 兜底；/api/repeat /api/add 不受影响（见 apply_conf_defaults_for_play 注释）
        const std::string form = request_form_params(rq);
        std::set<std::string> seenKeys;
        PlayParams p = apply_conf_defaults_for_play(parseForm(form, &seenKeys), seenKeys);   // 非 const：远程曲目会把 p.file 换成缓存路径
        if (p.dsd < 0) {
            rta::net::webui_set_status(400);
            return "{\"ok\":false,\"code\":\"dsd.invalid\",\"error\":\"DSD 倍率非法，请重新选择 PCM 或 DSD64–512 DoP\"}";
        }
        if (p.cueStartInvalid || p.cueEndInvalid)
            return "{\"ok\":false,\"error\":\"cue_start/cue_end/cs/ce 参数非法\"}";
        if (p.cueStart < 0.0 && p.cueEnd >= 0.0)
            return "{\"ok\":false,\"error\":\"cue_end/ce 需要同时提供 cue_start/cs（只给终点没有意义）\"}";
        if (p.cueStart >= 0.0 && p.cueEnd >= 0.0 && p.cueEnd <= p.cueStart)
            return "{\"ok\":false,\"error\":\"cue_start/cue_end/cs/ce 区间非法：终点必须大于起点\"}";
        // 远程曲目：先把原始文件完整下载到缓存，再走与本地完全相同的解码与 DSP 路径
        if (!p.remoteId.empty()) {
            std::string ferr;
            const std::string local = SourceManager::instance().fetch(p.remoteId, p.remoteSuffix, p.remoteTitle, ferr);
            if (local.empty())
                return std::string("{\"ok\":false,\"error\":\"获取远程曲目失败: ") + jesc(ferr) + "\"}";
            p.file = local;
        }
        if (p.file.empty()) return "{\"ok\":false,\"error\":\"未指定文件\"}";
        // F1：file 会进队列 → 播放线程 recent_add/meta_on_play/fs::u8path 全链消费，
        // 非法字节在这里挡下（播放线程里抛异常没有兜底，等于整进程退出）。
        if (!valid_utf8(p.file)) return utf8_path_reject(p.file);

        // CUE 分轨（2026-10-25）：参数在 HTTP 层先挡一道。
        // 这里只判"能不能自洽"（区间合法/后端适不适合），**不判越界** ——
        // 文件真实时长要解码后才知道，那一条在 play_one 里报（越界也绝不放行成"从头播"）。
        if (p.cueStart >= 0.0) {
            if (!(p.cueEnd >= 0.0) && p.cueEnd != -1.0)
                return "{\"ok\":false,\"error\":\"cue_end 非法（必须是 >=0 的秒数，或省略）\"}";
            if (p.cueEnd >= 0.0 && p.cueEnd <= p.cueStart)
                return "{\"ok\":false,\"error\":\"cue_start/cue_end 区间非法：cue_end 必须大于 cue_start\"}";
            if (p.backend == "upnp")
                return "{\"ok\":false,\"error\":\"UPnP 投放不支持 CUE 分轨（渲染器只能播整个文件），请切到本地后端\"}";
            // 越界尽量**同步**报（能判就判）：ffprobe 给不出时长（duration=0 = 未知）时不判，
            // 由 play_one 在解码后报 CUE_REJECT —— 两条路都必须报错，绝无"静默从头播"。
            const rta::audio::MediaInfo mi = rta::audio::probe_media(p.file);
            if (mi.duration > 0.0 && p.cueStart >= mi.duration)
                return std::string("{\"ok\":false,\"error\":\"") +
                       jesc("CUE 分轨起点越界：起点 " + std::to_string(p.cueStart) +
                            "s ≥ 文件时长 " + std::to_string(mi.duration) + "s") + "\"}";
            if (mi.duration > 0.0 && p.cueEnd > mi.duration + 0.5)
                return std::string("{\"ok\":false,\"error\":\"") +
                       jesc("CUE 分轨终点越界：终点 " + std::to_string(p.cueEnd) +
                            "s > 文件时长 " + std::to_string(mi.duration) + "s") + "\"}";
            play_log("PLAY_CUE cue=" + cue_range_text(p.cueStart, p.cueEnd) + " file=" + p.file);
        }

        // 2026-10-26：这里曾有 native_dsd_precheck（上游 6bd21a6 的 follow 判定移植），已移除。
        //   理由：mac 的 dsdNative 能力恒为 false（CoreAudio 无 ASIO 原生 DSD 通道），
        //   按采样率判定只会把用户引向「改成跟随源」——改了也没用，是误导。
        // 真正的修法是下面这条：**在 /api/play 入口直接拒绝 dsdnative=1**。
        //   修前缺陷（实测）：`POST /api/play?dsdnative=1` 返回 {"ok":true} 就放行了，
        //   而拒绝逻辑只在 direct_sdm_eligible()（DirectSDM 分支）里，普通播放路径
        //   根本不检查 ⟹ 用户看到"播放成功"却没有任何声音（Native DSD 在 mac 上不存在）。
        if (p.dsdNative) {
            const std::string why =
                "DSD Native 还没实现（它走 Native DSD 驱动通道，不是 DoP）。"
                "macOS 没有原生 DSD 驱动通路：请把输出封装改成 DoP（设置 → 输出 → DSD 封装）。";
            play_log("PLAY_REJECT dsdnative=1 file=" + p.file + " " + why);
            return std::string("{\"ok\":false,\"nativeDsd\":true,\"error\":\"") + jesc(why) + "\"}";
        }

        params_store(p);

        // 先停掉上一次（原子：并发点播放时不会撞 thread 赋值 terminate）
        g_upnpQueueActive.store(false);
        g_upnpPlayer.store(false);
        ps.stopJoin();
        // 一条会话原则（261024-01 #9）：开始新的本地播放时，停掉可能还在跑的投放会话，
        // 避免本机声卡与网络渲染器同时出声（两套控制互相打架）。
        //
        // 2026-10-30 真机 bug（用户实测）：这里以前**只清了 g_upnpPlayer 标志、从没真正 stop()**，
        // 与上一句注释承诺的行为不符。后果：切到本地后渲染器继续播、HTTP 供源还在跑，
        // /api/status 已改报本地而 /api/cast/state 仍 running=true ⟹ 界面卡在投放状态，
        // 只有手动「停止推流」才恢复。这里补上真正的那次 stop（backend=upnp 走下面的
        // upnp_start_track，它内部会先 stop，不要重复调用）。
        if (p.backend != "upnp" && rta::net::CastManager::instance().get_state().running) {
            rta::net::CastManager::instance().stop();
            play_log("CAST_STOP reason=switch-to-local backend=" + (p.backend.empty() ? "(default)" : p.backend));
        }
        {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.error.clear();
            ps.current = p.file;
        }
        size_t qCount = 0, qIndex = 0;
        bool qAppended = false;
        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            // 如果点的文件已在队列里，就从它开始播；否则**追加到队尾并定位**。
            // CUE 分轨（2026-10-25）：匹配必须带区间 —— 同一路径在一张 cue 专辑里出现 N 次，
            // 只按路径找会永远命中第 1 首（点第 3 轨听到第 1 轨）。
            //
            // #14 / B1（2026-10-29，本地实测 15 首队列点队列外第 16 首只剩 1 首）：
            // 修前这里 `clear(); push_back(want); index=0; sortBase.clear();` —— 一次单曲点播
            // 就把整列队列删掉并立即落盘（queue_save 紧跟在锁外）。用户丢的不只是内存里的队列，
            // 重启后也回不来。现在区分两种语义：
            //   · 单曲点播（本入口）＝ **追加并定位**，不删除任何既有项、不改它们的顺序/区间；
            //   · 整列替换（/api/queue/set、/api/lib/play 整张专辑）＝ 替换整列（那两个入口不动）。
            // 随机/排序的"原始顺序"快照也要同步追加，否则关掉随机/恢复默认排序时新曲会消失
            //（那是同一个 bug 的另一种形态：队列里有，但用户一还原顺序就丢）。
            const QItem want(p.file, p.cueStart, p.cueEnd);
            const bool hadSqPending = g_q.sqPending;
            const size_t sqIdx = g_q.sqPendingIndex;
            g_q.sqPending = false;
            g_q.sqPendingIndex = 0;

            size_t hit = g_q.items.size();
            // 显式 index 仅在语法合法、处于当前队列范围内且该槽位（path + CUE 区间）
            // 与请求 want 一致时采用；省略/非法/越界/不匹配时不猜测路径，回退旧的从 0 搜索。
            if (p.hasIndex) {
                if (p.indexValid && p.queueIndex < g_q.items.size() &&
                    g_q.items[p.queueIndex].same(want)) {
                    hit = p.queueIndex;
                }
            } else if (hadSqPending && sqIdx < g_q.items.size() &&
                       g_q.items[sqIdx].same(want)) {
                hit = sqIdx;
            }
            if (hit == g_q.items.size()) {
                for (size_t i = 0; i < g_q.items.size(); ++i)
                    if (g_q.items[i].same(want)) { hit = i; break; }
            }
            if (hit < g_q.items.size()) {
                g_q.index = hit;
            } else {
                g_q.items.push_back(want);
                if (!g_q.sortBase.empty()) g_q.sortBase.push_back(want);
                if (!g_q.base.empty()) g_q.base.push_back(want);
                g_q.index = g_q.items.size() - 1;
                qAppended = true;
            }
            qCount = g_q.items.size();
            qIndex = g_q.index;
        }
        queue_save();
        play_log(std::string("QUEUE_") + (qAppended ? "APPEND" : "LOCATE") +
                 " count=" + std::to_string(qCount) + " index=" + std::to_string(qIndex) +
                 " cue=" + cue_range_text(p.cueStart, p.cueEnd) + " file=" + p.file);
        ps.played.store(0);
        ps.total.store(0);
        // 后端 = UPnP / DLNA：曲目交给投放会话（cast_service），并起 upnp_queue_thread 托管自动下一曲。
        // 失败如实返回原因（note/前端 toast），绝不假装出声。
        if (p.backend == "upnp") {
            std::string err;
            if (!upnp_start_track(p, p.file, err)) {
                upnp_mark_player_state(p.file, false, err, p.upnpDev);
                ps.playing.store(false);
                ps.paused.store(false);
                g_upnpQueueActive.store(false);
                g_upnpPlayer.store(false);
                return std::string("{\"ok\":false,\"error\":\"") + jesc(err) + "\"}";
            }
            g_upnpPlayer.store(true);
            g_upnpQueueActive.store(true);
            upnp_note_started(p.file, p.upnpDev);
            ps.outRate = 0;
            ps.outBits = 0;
            ps.paused.store(false);
            ps.playing.store(true);
            const size_t st0 = qIndex;
            ps.restart([p, st0, rid=rta::diag::current_rid()] { rta::diag::ScopedRid diagRid(rid); upnp_queue_thread(p, st0); });
            return "{\"ok\":true,\"upnp\":true,\"count\":" + std::to_string(qCount) +
                   ",\"index\":" + std::to_string(qIndex) + "}";
        }
        ps.playing.store(true);
        const size_t st0 = qIndex;
        // restart 内部会 join 旧线程（上一步 stopJoin 已把它停掉），再接管新线程
        ps.restart([p, st0, rid=rta::diag::current_rid()] { rta::diag::ScopedRid diagRid(rid); return queue_thread(p, st0); });
        return "{\"ok\":true,\"count\":" + std::to_string(qCount) +
               ",\"index\":" + std::to_string(qIndex) + ",\"appended\":" +
               (qAppended ? "true" : "false") + "}";
    }

    if (rq.path.rfind("/api/qdel", 0) == 0) {
        ct = "application/json; charset=utf-8";
        size_t idx = 0;
        const size_t q = rq.path.find("?i=");
        if (q != std::string::npos) idx = (size_t)atoi(rq.path.c_str() + q + 3);
        size_t cnt = 0;
        bool removed = false;
        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            g_q.sqPending = false;
            g_q.sqPendingIndex = 0;
            if (idx < g_q.items.size()) {
                const QItem gone = g_q.items[idx];
                g_q.items.erase(g_q.items.begin() + (long long)idx);
                if (!g_q.sortBase.empty()) {
                    for (size_t i = 0; i < g_q.sortBase.size(); ++i) {
                        if (g_q.sortBase[i].same(gone)) {
                            g_q.sortBase.erase(g_q.sortBase.begin() + (long long)i);
                            break;
                        }
                    }
                }
                if (!g_q.base.empty()) {
                    for (size_t i = 0; i < g_q.base.size(); ++i) {
                        if (g_q.base[i].same(gone)) {
                            g_q.base.erase(g_q.base.begin() + (long long)i);
                            break;
                        }
                    }
                }
                if (g_q.index > idx && g_q.index > 0) --g_q.index;
                if (g_q.index >= g_q.items.size()) g_q.index = g_q.items.empty() ? 0 : g_q.items.size() - 1;
                removed = true;
            }
            cnt = g_q.items.size();
        }
        if (!removed) {
            // 越界索引（行尾 × 用旧 tag 连点、抽屉轮询期间列表已缩短）以前照样回 ok:true ⟹
            // 客户端只能看到"成功"，把没删掉的行也提示成「已移除」（2026-11-18 夜间评审 A1）。
            // 这里把"没删成"如实报成失败；web 端 api().then 忽略 ok，不会因此报错。
            return "{\"ok\":false,\"count\":" + std::to_string(cnt) +
                   ",\"error\":\"队列索引已过期\"}";
        }
        queue_save();
        return "{\"ok\":true,\"count\":" + std::to_string(cnt) + "}";
    }
    if (rq.path.rfind("/api/qmove", 0) == 0) {
        ct = "application/json; charset=utf-8";
        size_t from = 0, to = 0;
        { const size_t q = rq.path.find("?from="); if (q != std::string::npos) from = (size_t)atoi(rq.path.c_str() + q + 6); }
        { const size_t q = rq.path.find("&to=");   if (q != std::string::npos) to   = (size_t)atoi(rq.path.c_str() + q + 4); }
        size_t cnt = 0;
        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            g_q.sqPending = false;
            g_q.sqPendingIndex = 0;
            if (from < g_q.items.size() && to < g_q.items.size() && from != to) {
                const QItem cur = (g_q.index < g_q.items.size()) ? g_q.items[g_q.index] : QItem();
                QItem v = g_q.items[from];
                g_q.items.erase(g_q.items.begin() + (long long)from);
                g_q.items.insert(g_q.items.begin() + (long long)to, v);
                if (!cur.path.empty()) queue_reindex_locked(cur);
                // 随机模式下用户手动拖动：旧 base 快照已失效。
                // 若不清，关闭随机时 g_q.items 会被这份旧顺序覆盖，用户的手动调整凭空消失。
                // 随机模式下用户手动拖动：旧 base 快照已失效。
                // 若不清，关闭随机时 g_q.items 会被这份旧顺序覆盖，用户的手动调整凭空消失。
                if (g_q.shuffle_of()) g_q.base.clear();
            }
            cnt = g_q.items.size();
        }
        queue_save();
        return "{\"ok\":true,\"count\":" + std::to_string(cnt) + "}";
    }

    // ---------------- 队列排序（261027-02 #4）----------------
    // 两个入口：
    //   POST /api/qorder  body: files=<urlencoded>，值为按目标顺序排列的多行队列项（与 /api/queue/set 同格式）
    //   POST /api/qsort?by=default  —— 「恢复默认顺序」：把第一次排序前的快照整列还原
    if (rq.path.rfind("/api/qsort", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::string by = "default";
        { const size_t q = rq.path.find("?by="); if (q != std::string::npos) by = urlDecode(rq.path.substr(q + 4)); }
        if (by != "default") return "{\"ok\":false,\"error\":\"未知排序方式（只支持 by=default）\"}";
        size_t n = 0, newIndex = 0;
        bool had = false;
        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            g_q.sqPending = false;
            g_q.sqPendingIndex = 0;
            if (!g_q.sortBase.empty()) {
                const QItem cur = (g_q.index < g_q.items.size()) ? g_q.items[g_q.index] : QItem();
                g_q.items = g_q.sortBase;
                g_q.sortBase.clear();
                newIndex = queue_reindex_locked(cur);
                n = g_q.items.size();
                had = true;
            }
            if (!had) newIndex = g_q.index;
        }
        if (!had) return "{\"ok\":false,\"error\":\"没有可恢复的排序（队列本来就是默认顺序）\"}";
        queue_save();
        return "{\"ok\":true,\"by\":\"default\",\"n\":" + std::to_string(n) +
               ",\"index\":" + std::to_string(newIndex) + "}";
    }
    if (rq.path.rfind("/api/qorder", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::string files;
        {
            std::istringstream is(rq.body);
            std::string tok;
            while (std::getline(is, tok, '&')) {
                const size_t e = tok.find('=');
                if (e == std::string::npos) continue;
                if (urlDecode(tok.substr(0, e)) == "files") files = urlDecode(tok.substr(e + 1));
            }
        }
        std::vector<QItem> want;
        {
            std::istringstream ls(files);
            std::string line;
            while (std::getline(ls, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                want.push_back(item_from_line(line));
            }
        }
        for (const auto& w : want)
            if (!valid_utf8(w.path)) return utf8_path_reject(w.path);
        size_t n = 0, newIndex = 0;
        std::string err;
        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            if (want.size() != g_q.items.size()) {
                err = "顺序与队列条数不一致（" + std::to_string(want.size()) + " vs " +
                      std::to_string(g_q.items.size()) + "）";
            } else {
                std::vector<bool> used(g_q.items.size(), false);
                for (const auto& w : want) {
                    bool hit = false;
                    for (size_t i = 0; i < g_q.items.size(); ++i) {
                        if (used[i] || !g_q.items[i].same(w)) continue;
                        used[i] = true;
                        hit = true;
                        break;
                    }
                    if (!hit) { err = "顺序里出现了队列中没有的曲目"; break; }
                }
            }
            if (err.empty()) {
                const QItem cur = (g_q.index < g_q.items.size()) ? g_q.items[g_q.index] : QItem();
                if (g_q.sortBase.empty()) g_q.sortBase = g_q.items;
                g_q.items = std::move(want);
                g_q.sqPending = false;
                g_q.sqPendingIndex = 0;
                newIndex = queue_reindex_locked(cur);
                n = g_q.items.size();
                // 随机模式下手动排序：同 qmove，旧 base 快照必须作废。
                if (g_q.shuffle_of()) g_q.base.clear();
            }
        }
        if (!err.empty()) return std::string("{\"ok\":false,\"error\":\"") + jesc(err) + "\"}";
        queue_save();
        return "{\"ok\":true,\"n\":" + std::to_string(n) + ",\"index\":" + std::to_string(newIndex) + "}";
    }

    if (rq.path.rfind("/api/add", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::string formBody = rq.body;
        const size_t qpos = rq.path.find('?');
        if (qpos != std::string::npos) {
            const std::string q = rq.path.substr(qpos + 1);
            if (!q.empty()) {
                if (!formBody.empty()) formBody += "&";
                formBody += q;
            }
        }
        PlayParams p = parseForm(formBody);   // 非 const：远程曲目会把 p.file 换成缓存路径
        // 远程曲目：先把原始文件完整下载到缓存，再走与本地完全相同的解码与 DSP 路径
        if (!p.remoteId.empty()) {
            std::string ferr;
            const std::string local = SourceManager::instance().fetch(p.remoteId, p.remoteSuffix, p.remoteTitle, ferr);
            if (local.empty())
                return std::string("{\"ok\":false,\"error\":\"获取远程曲目失败: ") + jesc(ferr) + "\"}";
            p.file = local;
        }
        // 拖进来的是目录时，把里面的音频文件全部展开（最多 5000 个，递归）
        if (!p.file.empty() && !valid_utf8(p.file)) return utf8_path_reject(p.file);   // F1
        // M-2（2026-10-29）：入队必须**带上 CUE 区间**。修前这里只取 path（`emplace_back(f)`），
        // 于是"把 cue 专辑第 N 首加进队列"会退化成整轨从头播，重启后也无从恢复区间。
        // 区间自洽性在入队前先判（与 /api/play 同一口径）；目录展开不含区间。
        if (p.cueStartInvalid || p.cueEndInvalid)
            return "{\"ok\":false,\"error\":\"cue_start/cue_end/cs/ce 参数非法\"}";
        if (p.cueStart >= 0.0) {
            if (p.cueEnd >= 0.0 && p.cueEnd <= p.cueStart)
                return "{\"ok\":false,\"error\":\"cue_start/cue_end 区间非法：cue_end 必须大于 cue_start\"}";
        } else if (p.cueEnd >= 0.0) {
            return "{\"ok\":false,\"error\":\"cue_end 需要同时提供 cue_start（只给终点没有意义）\"}";
        }
        std::vector<QItem> addList;
        {
            std::error_code ec;
            if (fs::is_directory(fs::u8path(p.file), ec) && !ec) {
                static const char* kExt[] = { ".wav", ".flac", ".mp3", ".m4a", ".aac", ".ogg", ".opus",
                                              ".ape", ".wv", ".aiff", ".aif", ".dsf", ".dff", ".wma" };
                int guard = 0;
                for (auto it = fs::recursive_directory_iterator(fs::u8path(p.file), fs::directory_options::skip_permission_denied, ec);
                     it != fs::recursive_directory_iterator() && !ec && guard < 5000; it.increment(ec)) {
                    if (!it->is_regular_file(ec)) continue;
                    std::string ext = pathToUtf8(it->path().extension());
                    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
                    bool ok = false;
                    for (const char* e : kExt) if (ext == e) { ok = true; break; }
                    if (ok) { addList.emplace_back(pathToUtf8(it->path())); ++guard; }
                }
            } else {
                addList.emplace_back(p.file, p.cueStart, p.cueEnd);
            }
        }
        size_t cnt = 0;
        {
            // 注意：必须用独立作用域释放锁 —— queue_save() 内部会再次加锁，
            // 若在持锁状态下调用就会死锁（本轮踩到：服务端直接挂住，连接被关闭）。
            std::lock_guard<std::mutex> lk(g_q.mtx);
            g_q.sqPending = false;
            g_q.sqPendingIndex = 0;
            for (const auto& it : addList) {
                g_q.items.push_back(it);
                if (!g_q.base.empty()) g_q.base.push_back(it);
            }
            if (!addList.empty()) g_q.sortBase.clear();
            cnt = g_q.items.size();
        }
        queue_save();
        return "{\"ok\":true,\"count\":" + std::to_string(cnt) + "}";
    }

    // ---------------- 收藏（新增 /api/fav?file=...&on=1 与 /api/fav/list）----------------
    if (rq.path.rfind("/api/fav", 0) == 0) {
        ct = "application/json; charset=utf-8";
        fav_load_if_needed();
        if (rq.path.rfind("/api/fav/list", 0) == 0) {
            const bool wantMeta = rq.path.find("meta=1") != std::string::npos;
            std::vector<std::string> files;
            { std::lock_guard<std::mutex> lk(g_favMu); files.assign(g_favFiles.begin(), g_favFiles.end()); }

            std::map<std::string, rta::net::LibTrack> meta;
            if (wantMeta && !files.empty()) {
                std::set<std::string> want;
                for (const auto& f : files) want.insert(rta::net::lib_path_key(f));
                auto& lib = rta::net::Library::instance();
                const size_t n = lib.trackCount();
                for (size_t i = 0; i < n; ++i) {
                    rta::net::LibTrack t;
                    if (!lib.trackAt(i, t)) continue;
                    const std::string k = rta::net::lib_path_key(t.path);
                    if (want.count(k)) meta[k] = t;
                }
            }
            std::ostringstream j;
            j << "{\"ok\":true,\"files\":[";
            bool first = true;
            for (const auto& f : files) {
                if (!first) j << ",";
                first = false;
                if (!wantMeta) { j << "\"" << jesc(f) << "\""; continue; }
                const auto it = meta.find(rta::net::lib_path_key(f));
                j << "{\"file\":\"" << jesc(f) << "\"";
                if (it != meta.end()) {
                    j << ",\"title\":\"" << jesc(it->second.title) << "\""
                      << ",\"artist\":\"" << jesc(it->second.artist) << "\""
                      << ",\"album\":\"" << jesc(it->second.album) << "\""
                      << ",\"dur\":" << it->second.duration;
                }
                j << "}";
            }
            j << "]}";
            return j.str();
        }

        std::string file;
        std::string onStr = "1";
        auto parseKvs = [&](const std::string& query) {
            std::istringstream qs(query);
            std::string tok;
            while (std::getline(qs, tok, '&')) {
                const size_t eq = tok.find('=');
                if (eq == std::string::npos) continue;
                const std::string k = urlDecode(tok.substr(0, eq));
                const std::string v = urlDecode(tok.substr(eq + 1));
                if (k == "file") file = v;
                else if (k == "on") onStr = v;
            }
        };
        const size_t qpos = rq.path.find('?');
        if (qpos != std::string::npos) parseKvs(rq.path.substr(qpos + 1));
        if (!rq.body.empty()) parseKvs(rq.body);

        if (file.empty()) {
            return "{\"ok\":false,\"error\":\"缺少 file 参数\"}";
        }
        file = normalize_fav_path(file);
        bool on = (onStr == "1" || onStr == "true" || onStr == "on");
        bool saved = false;
        {
            std::lock_guard<std::mutex> lk(g_favMu);
            if (on) {
                g_favFiles.insert(file);
            } else {
                g_favFiles.erase(file);
            }
            saved = fav_save_locked();
        }
        // 落盘失败要如实告诉前端（否则「弹已收藏、重启全丢」）；内存里的集合已改，本次会话仍生效。
        std::ostringstream j;
        j << "{\"ok\":" << (saved ? "true" : "false")
          << ",\"file\":\"" << jesc(file) << "\",\"on\":" << (on ? "true" : "false");
        if (!saved) j << ",\"error\":\"收藏已生效但写入磁盘失败（目录不可写？），重启后可能丢失\"";
        j << "}";
        return j.str();
    }

    if (rq.path.rfind("/api/src", 0) == 0) {
        ct = "application/json; charset=utf-8";
        auto& mgr = SourceManager::instance();
        // 2026-10-24（用户 261024-01 #5）：单服务器 → 多服务器。
        //   GET  /api/src/config             → 服务器列表 + 当前启用（密码只回 hasPass，永不回明文）
        //   POST /api/src/config action=add|update|remove|active …
        //        （无 action 且带 kind/base/user/pass = 旧协议：更新当前启用服务器，保持兼容）
        if (rq.path.rfind("/api/src/config", 0) == 0) {
            if (rq.method == "POST") {
                std::map<std::string, std::string> f;
                std::istringstream is(rq.body);
                std::string tok;
                while (std::getline(is, tok, (char)38)) {
                    const size_t e = tok.find((char)61);
                    if (e == std::string::npos) continue;
                    f[urlDecode(tok.substr(0, e))] = urlDecode(tok.substr(e + 1));
                }
                auto gv = [&](const char* k) {
                    const auto it = f.find(k);
                    return it == f.end() ? std::string() : it->second;
                };
                const std::string action = gv("action");
                if (action == "add" || action == "update" ||
                    (action.empty() && !gv("kind").empty() && gv("id").empty() && f.count("base"))) {
                    SourceConfig c;
                    c.kind = gv("kind").empty() ? "subsonic" : gv("kind");
                    c.base = gv("base");
                    c.user = gv("user");
                    c.pass = gv("pass");
                    c.name = gv("name");
                    if (!c.valid())
                        return "{\"ok\":false,\"error\":\"请先填写服务器地址与用户名\"}";
                    const std::string id = gv("id");
                    if (action == "add" || (action.empty() && id.empty())) {
                        const std::string nid = mgr.add_server(c);
                        return std::string("{\"ok\":true,\"id\":\"") + jesc(nid) + "\"}";
                    }
                    if (!mgr.update_server(id, c, /*keepPass=*/true))
                        return "{\"ok\":false,\"error\":\"服务器不存在（可能已被删除）\"}";
                    return "{\"ok\":true,\"id\":\"" + jesc(id) + "\"}";
                }
                if (action == "remove") {
                    const bool ok = mgr.remove_server(gv("id"));
                    return std::string("{\"ok\":") + (ok ? "true" : "false") +
                           ",\"error\":\"" + (ok ? "" : "服务器不存在（可能已被删除）") + "\"}";
                }
                if (action == "active") {
                    const bool ok = mgr.set_active(gv("id"));
                    return std::string("{\"ok\":") + (ok ? "true" : "false") +
                           ",\"error\":\"" + (ok ? "" : "服务器不存在或地址、用户名未填写") + "\"}";
                }
                // 旧协议只接受显式配置字段；空 POST/未知 action 不是一次配置更新。
                // 否则未配置时的读取误用会创建空占位，后续 add 又会把它保留为 active。
                if (!action.empty() || (!f.count("kind") && !f.count("base") &&
                                        !f.count("user") && !f.count("pass")))
                    return "{\"ok\":false,\"error\":\"未提供有效的服务器配置操作\"}";
                SourceConfig c = mgr.config();
                if (f.count("kind")) c.kind = gv("kind");
                if (f.count("base")) c.base = gv("base");
                if (f.count("user")) c.user = gv("user");
                if (f.count("pass")) c.pass = gv("pass");
                if (!c.valid())
                    return "{\"ok\":false,\"error\":\"请先填写服务器地址与用户名\"}";
                mgr.set_config(c);
                return "{\"ok\":true}";
            }
            const std::vector<SourceConfig> list = mgr.servers();
            const std::string act = mgr.active_id();
            const SourceConfig cur = mgr.config();
            std::ostringstream j;
            j << "{\"ok\":true,\"configured\":" << (cur.valid() ? "true" : "false")
              << ",\"active\":\"" << jesc(act) << "\""
              << ",\"kind\":\"" << jesc(cur.kind) << "\""
              << ",\"base\":\"" << jesc(cur.base) << "\""
              << ",\"user\":\"" << jesc(cur.user) << "\""
              << ",\"cache\":" << mgr.cache_count()
              << ",\"servers\":[";
            for (size_t i = 0; i < list.size(); ++i) {
                if (i) j << ",";
                j << "{\"id\":\"" << jesc(list[i].id) << "\""
                  << ",\"name\":\"" << jesc(list[i].display_name()) << "\""
                  << ",\"kind\":\"" << jesc(list[i].kind) << "\""
                  << ",\"base\":\"" << jesc(list[i].base) << "\""
                  << ",\"user\":\"" << jesc(list[i].user) << "\""
                  << ",\"hasPass\":" << (list[i].pass.empty() ? "false" : "true")
                  << ",\"active\":" << (list[i].id == act ? "true" : "false") << "}";
            }
            j << "]}";
            return j.str();
        }
        if (rq.path.rfind("/api/src/ping", 0) == 0) {
            std::string err;
            bool ok = false;
            if (rq.method == "POST") {
                // 表单里还没保存的服务器也能先测：kind/base/user/pass 直接带进来
                std::map<std::string, std::string> f;
                std::istringstream is(rq.body);
                std::string tok;
                while (std::getline(is, tok, (char)38)) {
                    const size_t e = tok.find((char)61);
                    if (e == std::string::npos) continue;
                    f[urlDecode(tok.substr(0, e))] = urlDecode(tok.substr(e + 1));
                }
                auto gv = [&](const char* k) {
                    const auto it = f.find(k);
                    return it == f.end() ? std::string() : it->second;
                };
                const std::string id = gv("id");
                if (!id.empty() && gv("base").empty()) {
                    ok = mgr.ping_server(id, err);
                } else {
                    SourceConfig c;
                    c.kind = gv("kind").empty() ? "subsonic" : gv("kind");
                    c.base = gv("base");
                    c.user = gv("user");
                    c.pass = gv("pass");
                    ok = mgr.ping_config(c, err);
                }
            } else {
                std::string id;
                const size_t q = rq.path.find("?id=");
                if (q != std::string::npos) id = urlDecode(rq.path.substr(q + 4));
                ok = id.empty() ? mgr.ping(err) : mgr.ping_server(id, err);
            }
            return std::string("{\"ok\":") + (ok ? "true" : "false") + ",\"error\":\"" + jesc(err) + "\"}";
        }
        if (rq.path.rfind("/api/src/browse", 0) == 0 || rq.path.rfind("/api/src/search", 0) == 0) {
            const bool isSearch = rq.path.rfind("/api/src/search", 0) == 0;
            std::string key;
            const size_t q = rq.path.find(isSearch ? "?q=" : "?id=");
            if (q != std::string::npos) key = urlDecode(rq.path.substr(q + (isSearch ? 3 : 4)));
            std::string err;
            std::vector<SubEntry> v;
            if (isSearch) v = mgr.search(key, err);
            else if (key.empty()) v = mgr.indexes(err);
            else v = mgr.browse(key, err);
            std::ostringstream j;
            j << "{\"ok\":true,\"key\":\"" << jesc(key) << "\",\"err\":\"" << jesc(err) << "\",\"items\":[";
            for (size_t i = 0; i < v.size(); ++i) {
                if (i) j << ",";
                j << "{\"id\":\"" << jesc(v[i].id) << "\""
                  << ",\"t\":\"" << jesc(v[i].title) << "\""
                  << ",\"ar\":\"" << jesc(v[i].artist) << "\""
                  << ",\"al\":\"" << jesc(v[i].album) << "\""
                  << ",\"sf\":\"" << jesc(v[i].suffix) << "\""
                  << ",\"dur\":" << v[i].duration
                  << ",\"dir\":" << (v[i].isDir ? "true" : "false")
                  << ",\"cv\":\"" << jesc(v[i].coverId) << "\"}";
            }
            j << "]}";
            return j.str();
        }
        if (rq.path.rfind("/api/src/cover", 0) == 0) {
            std::string id;
            const size_t q = rq.path.find("?id=");
            if (q != std::string::npos) id = urlDecode(rq.path.substr(q + 4));
            std::vector<unsigned char> bytes;
            if (!id.empty()) { auto rr = mgr.cover(id); if (rr.ok) bytes = rr.body; }
            ct = "image/jpeg";
            return std::string(bytes.begin(), bytes.end());
        }
        return "{\"ok\":false,\"error\":\"unknown src api\"}";
    }
    // ---------------- 数据源注册表(P1.5;设置页动态渲染依据) ----------------
    // GET /api/providers → 注册表内容 + 当前开关状态(rlplayer-settings.conf,旧键迁移读取)。
    // UI 启动时拉一次,按 items 逐源渲染 metasrc_<id> 开关 —— 新增数据源前端零改动。
    if (rq.path.rfind("/api/providers", 0) == 0) {
        ct = "application/json; charset=utf-8";
        const MetaSettings ms = meta_settings_load();
        std::ostringstream j;
        j << "{\"ok\":true,\"items\":[";
        bool first = true;
        // 2026-11-07（1.1.4-beta3）：顺序即优先级。items 按用户顺序（metasrcorder）返回，
        // 前端按数组顺序渲染即可；同时回一份规范化的 order 字符串，前端保存时原样写回，
        // 免得两端各算一套排列。pv_ordered 保证「长度 == 注册表大小、无未知 id、无重复」。
        for (const rta::meta::ProviderDesc* pp : rta::meta::pv_ordered(ms.order)) {
            const rta::meta::ProviderDesc& pd = *pp;
            if (!first) j << ",";
            first = false;
            const auto it = ms.srcOn.find(pd.id);
            const bool on = (it == ms.srcOn.end()) ? true : it->second;
            j << "{\"id\":\"" << jesc(pd.id) << "\",\"name\":\"" << jesc(pd.name)
              << "\",\"on\":" << (on ? "true" : "false")
              << ",\"canSearch\":" << (pd.canSearch ? "true" : "false")
              << ",\"canLyric\":" << (pd.canLyric ? "true" : "false") << "}";
        }
        j << "],\"order\":\"" << jesc(rta::meta::pv_order_join(rta::meta::pv_parse_order(ms.order))) << "\""
          // 2026-11-07：出厂默认顺序单独回一份 —— 设置页的「恢复默认」必须复位到**出厂**，
          // 不能复位成「这次打开页面时后端报的那份」（那等于把用户改过的顺序当成默认）。
          << ",\"defaultOrder\":\"" << jesc(rta::meta::pv_order_join(rta::meta::pv_parse_order(std::string()))) << "\""
          << ",\"llm\":" << (ms.llm ? "true" : "false")
          << ",\"aiFill\":" << (ms.aiFill ? "true" : "false")
          << ",\"on\":" << (ms.on ? "true" : "false") << "}";
        return j.str();
    }
    // ---------------- 单曲元数据补全(同步;按设置组装 EnrichOpts) ----------------
    // /api/enrich?file=...&force=1 → enrich_track 结果 JSON。正常命中数秒返回;
    // 全源超时的最坏情形可能超 20s(enrich.h 头注「未解决项」如实记录)。
    if (rq.path.rfind("/api/enrich", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::string file;
        bool force = false;
        {
            const size_t q = rq.path.find("?file=");
            if (q != std::string::npos) {
                const std::string rest = rq.path.substr(q + 6);
                const size_t amp = rest.find("&force=");
                if (amp != std::string::npos) {
                    file = urlDecode(rest.substr(0, amp));
                    force = rest.compare(amp + 7, 1, "1") == 0;
                } else {
                    file = urlDecode(rest);
                }
            }
        }
        if (file.empty()) return "{\"ok\":false,\"error\":\"未指定文件\"}";
        if (!valid_utf8(file)) return utf8_path_reject(file);   // F1：enrich_track 内部走 u8string→fs::path
        const rta::meta::EnrichStats st = rta::meta::enrich_track(file, force, meta_opts_from_settings());
        std::ostringstream j;
        j << "{\"ok\":" << (st.ok ? "true" : "false")
          << ",\"skipped\":" << (st.skipped ? "true" : "false")
          << ",\"nCand\":" << st.nCand
          << ",\"bestScore\":" << st.bestScore
          << ",\"bestSource\":\"" << jesc(st.bestSource) << "\""
          << ",\"confident\":" << (st.confident ? "true" : "false")
          << ",\"fields\":[";
        for (size_t i = 0; i < st.fieldsFilled.size(); ++i) {
            if (i) j << ",";
            j << "\"" << jesc(st.fieldsFilled[i]) << "\"";
        }
        j << "],\"note\":\"" << jesc(st.note) << "\"}";
        return j.str();
    }

    if (rq.path.rfind("/api/meta", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::string file;
        const size_t q = rq.path.find("?file=");
        if (q != std::string::npos) file = urlDecode(rq.path.substr(q + 6));
        if (file.empty()) return "{\"ok\":false,\"error\":\"未指定文件\"}";
        if (!valid_utf8(file)) return utf8_path_reject(file);   // F1：probe_media/get_cover 内部有 u8path
        const MediaInfo mi = probe_media_memoized(file);   // beta8：mtime/size 键缓存，切歌不再重新 fork ffprobe
        std::string mime;
        // 只探测有没有封面（不把图片塞进 JSON）
        auto c = get_cover(file, mime);
        bool hasCover = c.size() > 128;
        // 2026-11-08（1.1.4-beta7 #2）：本曲没有可用封面时回退到所属专辑封面。
        // 前端 loadMeta 只在 hasCover 为真时才请求 /api/cover?file=…，所以这里必须与
        // 封面端点同口径；否则后端能兜底、前端却根本不发请求，用户看到的还是空白。
        bool coverFromAlbum = false;
        if (!hasCover && !file.empty() && cover_track_album_available(file)) {
            hasCover = true;
            coverFromAlbum = true;
        }
        // MetaStore 补全结果覆盖输出(P1):记录里值非空才覆盖;albumArtist/year/lyrics 是新增键
        rta::meta::TrackMeta tm;
        const bool haveMeta = rta::meta::MetaStore::instance().load(file, tm, true);
        std::string fTitle = mi.title, fArtist = mi.artist, fAlbum = mi.album, fGenre = mi.genre;
        std::string fAlbumArtist, fYear, fLyrics;
        std::map<std::string, std::string> metaSrc;     // 字段 → MetaValue.source(溯源表)
        auto metaOverride = [&](const char* key, std::string& dst) {
            if (!haveMeta) return;
            const auto it = tm.fields.find(key);
            if (it != tm.fields.end() && !it->second.value.empty()) {
                dst = it->second.value;
                metaSrc[key] = it->second.source;
            }
        };
        metaOverride("title", fTitle);
        metaOverride("artist", fArtist);
        metaOverride("album", fAlbum);
        metaOverride("albumArtist", fAlbumArtist);
        metaOverride("year", fYear);
        metaOverride("genre", fGenre);
        metaOverride("lyrics", fLyrics);

        // 简介可用性标志（2026-10-23 用户 261023-03 #2/#3/#5）
        // 单曲播放整页据此决定：是否显示简介板块、是否显示「正在整理资料…」加载行。
        // key 一律从 exe 同目录 rlplayer-llm.conf 读（与设置页 /api/llm 写的同一份，
        // 不随进程工作目录漂移 —— 旧实现先读 "./rlplayer-llm.conf"，从别的 cwd 启动就漏判）。
        const MetaSettings msMeta = meta_settings_load();
        const std::string metabaseDir = path_in_exe_dir("rlplayer-meta");
        bool hasKeyMeta = false;
        {
            const rta::meta::LlmConfig cfg = rta::meta::llm_config_load(llm_conf_path());
            hasKeyMeta = !cfg.apiKey.empty();
        }
        std::string summaryKind = "";
        std::string summaryTarget = "";
        std::string summaryArtist = "";
        std::string summaryEid = "";
        bool summaryCached = false;
        // 单曲播放页显示的是【所属专辑】的简介，不是每首歌各调一次（用户 261023-03 #3）。
        // 但标签缺失/在线补全把 album 覆盖成歌名时（实测：合辑单曲、假文件被在线匹配），
        // 若仍按 release 生成就会变成「每首歌一次调用」→ 烧钱且内容重复。
        // 这里加一道保守回退：album 为空或 album==title 时改按【艺术家】取 person 简介（按艺术家缓存一次）。
        // 实体 ID 里的 artist 必须与前端请求时带的 artist 完全一致，否则同一张专辑会算出
        // 两个缓存键 → 明明有缓存却闪「正在整理资料」/ 重复付费（2026-10-23 DEBUG 定位）。
        // 统一口径：albumArtist 优先，缺省用 artist；并把它作为 summaryArtist 回给前端。
        const std::string album_artist_for_key = !fAlbumArtist.empty() ? fAlbumArtist : fArtist;
        const bool album_usable = !fAlbum.empty() && fAlbum != fTitle;
        if (album_usable) {
            summaryKind = "release";
            summaryTarget = fAlbum;
            summaryArtist = album_artist_for_key;
            summaryEid = (!album_artist_for_key.empty())
                ? rta::meta::entity_make_id("release", rta::meta::entity_norm(album_artist_for_key) + "\x1f" + rta::meta::entity_norm(fAlbum))
                : rta::meta::entity_id(rta::meta::EntityKind::Release, fAlbum);
        } else if (!album_artist_for_key.empty()) {
            summaryKind = "person";
            summaryTarget = album_artist_for_key;
            summaryArtist = album_artist_for_key;
            summaryEid = rta::meta::entity_id(rta::meta::EntityKind::Person, album_artist_for_key);
        }
        bool summaryCacheOk = false;   // 有任何可读缓存（含已过期 → 无 key 时的离线回退）
        if (!summaryEid.empty()) {
            rta::meta::SummaryResult srCached;
            std::string cErr;
            if (rta::meta::summary_load_cache(metabaseDir, summaryEid, "zh", srCached, &cErr) && srCached.ok) {
                summaryCacheOk = true;
                summaryCached = !rta::meta::summary_is_expired(srCached);
            }
        }
        // 可用 = 开关开 且（有缓存 或 有 key 能现场整理）。三者任一不成立 → 前端干脆不显示板块。
        const bool summaryAvailable = msMeta.summary && (summaryCacheOk || hasKeyMeta);
        // v3.3.11 /api/meta 的 coverSource：前端靠它判断「自动」封面按钮是否该出现。
        // 上游词表 manual / online / extracted / embed / none；本仓手动封面落在 cover_manual_dir()，
        // 故这里只需区分 manual 与其余（缺失该字段时原生页只能让按钮常显，即旧偏差）。
        // v3.3.11 /api/meta 的 coverSource：前端靠它判断「自动」封面按钮是否该出现。
        // 上游词表 manual / online / extracted / embed / none；本仓手动封面落在 cover_manual_dir()，
        // 故这里只需区分 manual 与其余（缺失该字段时原生页只能让按钮常显，即旧偏差）。
        const std::string coverSource = cover_manual_active_for(file)
            ? std::string("manual")
            : (hasCover ? std::string("embed") : std::string("none"));
        std::ostringstream j;
        j << "{\"ok\":true"
          << ",\"title\":\"" << jesc(fTitle) << "\""
          << ",\"artist\":\"" << jesc(fArtist) << "\""
          << ",\"album\":\"" << jesc(fAlbum) << "\""
          << ",\"albumArtist\":\"" << jesc(fAlbumArtist) << "\""
          << ",\"year\":\"" << jesc(fYear) << "\""
          << ",\"genre\":\"" << jesc(fGenre) << "\""
          << ",\"lyrics\":\"" << jesc(fLyrics) << "\""
          << ",\"date\":\"" << jesc(mi.date) << "\""
          << ",\"track\":\"" << jesc(mi.track) << "\""
          << ",\"codec\":\"" << jesc(mi.codec) << "\""
          << ",\"sampleRate\":" << mi.sampleRate
          << ",\"channels\":" << mi.channels
          << ",\"bits\":" << mi.bits
          << ",\"hasCover\":" << (hasCover ? "true" : "false")
          << ",\"coverSource\":\"" << jesc(coverSource) << "\""
          << ",\"coverFromAlbum\":" << (coverFromAlbum ? "true" : "false")
          << ",\"meta\":{\"enriched\":" << (meta_enriched(tm) ? "true" : "false")   // F2：真被在线补过才算
          << ",\"sources\":{";
        {
            bool firstS = true;
            for (const auto& kv : metaSrc) {
                if (!firstS) j << ",";
                firstS = false;
                j << "\"" << jesc(kv.first) << "\":\"" << jesc(kv.second) << "\"";
            }
        }
        j << "}}"
          << ",\"summaryAvailable\":" << (summaryAvailable ? "true" : "false")
          << ",\"summaryCached\":" << (summaryCached ? "true" : "false")
          << ",\"summaryCacheOk\":" << (summaryCacheOk ? "true" : "false")
          << ",\"summaryKind\":\"" << jesc(summaryKind) << "\""
          << ",\"summaryTarget\":\"" << jesc(summaryTarget) << "\""
          << ",\"summaryArtist\":\"" << jesc(summaryArtist) << "\""
          << ",\"hasLlmKey\":" << (hasKeyMeta ? "true" : "false")
          << ",\"summaryEnabled\":" << (msMeta.summary ? "true" : "false")
          << "}";
        return j.str();
    }

    // ---------------- 标签写回(P2):预览 / 起批 / 状态轮询 ----------------
    // GET  /api/writeback(?dry=1)   纯只读扫描:记录数/可写数(有非空字段且非 DSD)/
    //                               逐条预览 JSON;不跑 ffmpeg、不写任何文件
    // POST /api/writeback {"apply":true}  起后台线程执行 writeback_library,立即返回;
    //                               已有批次在跑时 {"ok":false,"running":true}
    // GET  /api/writeback/status    {"running","done","total","written","skipped",
    //                               "failed","lastFailures"[≤10],"error"}
    if (rq.path.rfind("/api/writeback", 0) == 0) {
        ct = "application/json; charset=utf-8";
        if (rq.path.rfind("/api/writeback/status", 0) == 0) {
            std::lock_guard<std::mutex> lk(g_wb.mtx);
            std::ostringstream j;
            j << "{\"ok\":true,\"running\":" << (g_wb.running ? "true" : "false")
              << ",\"dryRun\":" << (g_wb.dryRun ? "true" : "false")
              << ",\"done\":" << g_wb.done << ",\"total\":" << g_wb.total
              << ",\"written\":" << g_wb.written << ",\"skipped\":" << g_wb.skipped
              << ",\"failed\":" << g_wb.failed
              << ",\"error\":\"" << jesc(g_wb.err) << "\",\"lastFailures\":[";
            for (size_t i = 0; i < g_wb.lastFailures.size(); ++i) {
                if (i) j << ",";
                j << "{\"file\":\"" << jesc(g_wb.lastFailures[i].first)
                  << "\",\"err\":\"" << jesc(g_wb.lastFailures[i].second) << "\"}";
            }
            j << "]}";
            return j.str();
        }
        if (rq.method == "POST") {
            bool apply = false;
            const rta::net::Json jb = rta::net::json_parse(rq.body);
            if (jb.type == rta::net::Json::Obj && jb.has("apply"))
                apply = (jb["apply"].type == rta::net::Json::Bool) ? jb["apply"].b
                                                                   : (jb["apply"].n() != 0.0);
            if (!writeback_start(apply))
                return "{\"ok\":false,\"started\":false,\"running\":true,"
                       "\"error\":\"已有写回批次在进行中(见 /api/writeback/status)\"}";
            return std::string("{\"ok\":true,\"started\":true,\"apply\":") +
                   (apply ? "true" : "false") + "}";
        }
        // GET:预览扫描(纯只读,无 IO 写)
        const WbPreview w = writeback_preview_scan();
        std::ostringstream j;
        j << "{\"ok\":" << (w.err.empty() ? "true" : "false")
          << ",\"total\":" << w.total << ",\"writable\":" << w.writable
          << ",\"skipped\":" << w.skipped;
        if (!w.err.empty()) j << ",\"error\":\"" << jesc(w.err) << "\"";
        j << ",\"items\":[";
        for (size_t i = 0; i < w.items.size(); ++i) {
            if (i) j << ",";
            j << "{\"file\":\"" << jesc(w.items[i].file) << "\",\"writable\":"
              << (w.items[i].writable ? "true" : "false")
              << ",\"fields\":\"" << jesc(w.items[i].fields)
              << "\",\"reason\":\"" << jesc(w.items[i].reason) << "\"}";
        }
        j << "]}";
        return j.str();
    }

    // ---------------- 资料层(P3④a 实体权威文本与来源 materials): GET /api/entity/knowledge ----------------
    if (rq.path.rfind("/api/entity/knowledge", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::string kindStr = "person";
        std::string name;
        std::string lang = "zh";
        bool refresh = false;

        const size_t qpos = rq.path.find('?');
        if (qpos != std::string::npos) {
            std::istringstream is(rq.path.substr(qpos + 1));
            std::string tok;
            while (std::getline(is, tok, '&')) {
                const size_t eq = tok.find('=');
                if (eq == std::string::npos) continue;
                const std::string k = urlDecode(tok.substr(0, eq));
                const std::string v = urlDecode(tok.substr(eq + 1));
                if (k == "kind") kindStr = v;
                else if (k == "name") name = v;
                else if (k == "refresh") refresh = (v == "1" || v == "true");
                else if (k == "lang") lang = v;
            }
        }
        if (name.empty()) {
            return "{\"ok\":false,\"entity\":{\"id\":\"\",\"kind\":\"" + jesc(kindStr) +
                   "\",\"name\":\"\"},\"materials\":[],\"errors\":[{\"source\":\"params\",\"error\":\"未指定实体名称\"}],\"from_cache\":false,\"offline\":false}";
        }
        rta::meta::EntityKind ek = rta::meta::EntityKind::Person;
        if (!rta::meta::entity_kind_from_tag(kindStr, ek)) {
            return "{\"ok\":false,\"entity\":{\"id\":\"\",\"kind\":\"" + jesc(kindStr) +
                   "\",\"name\":\"" + jesc(name) + "\"},\"materials\":[],\"errors\":[{\"source\":\"params\",\"error\":\"未知实体类型: " + jesc(kindStr) + "\"}],\"from_cache\":false,\"offline\":false}";
        }

        rta::meta::KnowledgeOpts opts;
        opts.metabase = path_in_exe_dir("rlplayer-meta");
        opts.refresh = refresh;
        if (!lang.empty()) opts.lang = lang;

        const std::string entId = rta::meta::entity_id(ek, name);
        const std::string kindTag = rta::meta::entity_kind_tag(ek);
        const std::string jobKey = entId + "|" + opts.lang;

        // 1.1.5-beta2 M-12：handler 线程绝不做网络。
        // (a) fresh v6 缓存（按 lang 分文件）→ 同步秒回，from_cache=true + cache_ver。
        if (!refresh) {
            std::vector<rta::meta::KnowledgeMaterial> cached;
            bool fresh = false, stale = false;
            int cacheVer = 0;
            std::string peekErr;
            if (rta::meta::knowledge_peek_cache(opts.metabase, entId, opts.lang,
                                                cached, fresh, stale, &cacheVer, &peekErr) && fresh) {
                rta::meta::KnowledgeResult kr;
                kr.entityId = entId;
                kr.materials = std::move(cached);
                kr.from_cache = true;
                kr.offline = false;
                kr.stale = false;
                kr.cache_ver = cacheVer;
                return knowledge_json_from_result(kr, entId, kindTag, name, false);
            }
        }

        // (b) 已有 done 结果：一次性交付后 JobRegistry 会移除记录（下次走 fresh 缓存）。
        std::string doneBody;
        if (g_knowledge_jobs.takeDone(jobKey, doneBody)) return doneBody;

        // (c) 起/复用后台 job（refresh=1 也复用正在跑的同一 job，避免连点放大）。
        g_knowledge_jobs.reapDone(600000);   // 10 分钟前无人取走的 done 记录，避免表无限增长
        std::uint64_t generation = 0;
        const bool started = g_knowledge_jobs.tryStart(jobKey, generation);
        if (started) {
            play_log("KNOWLEDGE generate(async) kind=" + kindStr + " name=" + name +
                     " eid=" + entId + " lang=" + opts.lang +
                     (refresh ? " refresh=1" : ""));
            knowledge_job_start_fn(jobKey, generation, name, entId, kindTag, name,
                [ek, name, opts]() { return rta::meta::knowledge_fetch(ek, name, opts); });
        } else if (g_knowledge_jobs.isShutdown()) {
            // 退出已开始且没有在途/已完成结果：明确回错误，绝不留一个永远 pending 的轮询。
            return "{\"ok\":false,\"pending\":false,\"error\":\"系统退出中\","
                   "\"entity\":{\"id\":\"" + jesc(entId) + "\",\"kind\":\"" + jesc(kindTag) +
                   "\",\"name\":\"" + jesc(name) + "\"},"
                   "\"materials\":[],\"errors\":[],\"from_cache\":false,\"offline\":false,"
                   "\"stale\":false,\"cache_ver\":0}";
        }
        // 否则：同一 key 已有 job 在跑 → 复用，直接返回 pending（连点 5 次只 1 个任务）。

        // (d) 立即返回 pending（<50ms）：retryAfterMs 钳在 250..1500，elapsedMs 单调递增。
        const long long elapsedMs = g_knowledge_jobs.elapsedMs(jobKey);
        const long long retryMs = g_knowledge_jobs.retryAfterMs(jobKey);
        std::ostringstream p;
        p << "{\"ok\":false,\"pending\":true,\"knowledge\":true,"
          << "\"entity\":{"
          << "\"id\":\"" << jesc(entId) << "\","
          << "\"kind\":\"" << jesc(kindTag) << "\","
          << "\"name\":\"" << jesc(name) << "\"},"
          << "\"retryAfterMs\":" << retryMs
          << ",\"elapsedMs\":" << elapsedMs << "}";
        return p.str();
    }

    // ---------------- 资料层(P3③ 检索综合): GET /api/entity/summary ----------------
    if (rq.path.rfind("/api/entity/summary", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::string kindStr = "person";
        std::string name;
        std::string artist;
        std::string lang = "zh";
        // 1.1.5-beta2 M-13 / U5：track 的文件名兜底与专辑上下文；非 track 路径 album 也透
        // 传进 ropts.album 作为 release 检索上下文（无参数时保持旧行为）。
        std::string album;
        std::string genre;
        std::string file;
        bool refresh = false;

        const size_t qpos = rq.path.find('?');
        if (qpos != std::string::npos) {
            std::istringstream is(rq.path.substr(qpos + 1));
            std::string tok;
            while (std::getline(is, tok, '&')) {
                const size_t eq = tok.find('=');
                if (eq == std::string::npos) continue;
                const std::string k = urlDecode(tok.substr(0, eq));
                const std::string v = urlDecode(tok.substr(eq + 1));
                if (k == "kind") kindStr = v;
                else if (k == "name") name = v;
                else if (k == "artist") artist = v;
                else if (k == "refresh") refresh = (v == "1" || v == "true");
                else if (k == "lang") lang = v;
                else if (k == "album") album = v;
                else if (k == "genre") genre = v;
                else if (k == "file") file = v;
            }
        }
        if (name.empty()) {
            return "{\"ok\":false,\"error\":\"未指定实体名称\"}";
        }
        // ---- 歌曲级简介（261023-04 #7）：没有任何权威源可引，走 AI 自有知识 + unverified 标注，
        //      按 artist+title 归键缓存；同样把这个耗时操作放后台线程，前端轮询。 ----
        if (kindStr == "track" || kindStr == "song") {
            // 1.1.5-beta2 M-13（Lead 集成修正，API smoke 红→绿）：
            // name/artist/album 是前端按 /api/meta（ffprobe + MetaStore 补全后的合并结果）
            // 拼出来的实体身份；CUE 虚拟轨 / 在线补全的曲目，标签可能根本不在音频文件里。
            // 因此 file= 的语义是「**仅当 UI 身份不足时**才用文件名兜底」，绝不能反过来
            // 用 probe_media(file) 的原始标签覆盖 UI 身份 —— 那会把 U5 要解决的「同名异曲」
            // 变回「整轨文件名」，而且纯曲号文件名会误判 insufficient（实测 [A] 红）。
            //
            // 只有一种例外：UI 的 name 就是文件名本身（loadMeta 在 /api/meta 没有 title 时
            // 用 nam(f) 兜底）。这时 name 不是真标签，要交给 resolve_track_identity 拆成
            // artist/title；判据是「name 等于 file 的 basename 或去扩展名 stem」。
            std::string trackTitle = name;
            std::string trackArtist = artist;
            std::string trackAlbum = album;
            std::string identityJson;
            if (!file.empty()) {
                std::string base = file, stem = file;
                const size_t slash = base.find_last_of("/\\");
                if (slash != std::string::npos) base = base.substr(slash + 1);
                stem = base;
                const size_t dot = stem.find_last_of('.');
                if (dot != std::string::npos && dot > 0) stem = stem.substr(0, dot);
                const bool nameIsFilename = !name.empty() && (name == base || name == stem);
                const bool uiHasIdentity = !nameIsFilename && !name.empty();

                const MediaInfo mi = probe_media_memoized(file);
                // tag 侧只喂 probe 结果（可能全空）；UI 的有效身份作为「已知字段」传进去，
                // resolve_track_identity 的 tag 优先规则会保留它，只在缺字段时补文件名。
                const rta::meta::TrackIdentity ti = rta::meta::resolve_track_identity(
                    uiHasIdentity ? name : mi.title,
                    uiHasIdentity ? artist : mi.artist,
                    uiHasIdentity ? album : mi.album,
                    file);
                if (!ti.sufficient) {
                    const std::string reason = ti.reason.empty() ? "资料不足：缺少艺术家与曲名" : ti.reason;
                    return "{\"ok\":false,\"insufficient\":true,\"error\":\"" + jesc(reason) +
                           "\",\"summaryKind\":\"track\",\"summaryCached\":false}";
                }
                trackTitle = ti.title;
                trackArtist = ti.artist;
                trackAlbum = ti.album;
                if (trackAlbum.empty()) trackAlbum = album;
                std::ostringstream ij;
                ij << ",\"identity\":{"
                   << "\"title\":\"" << jesc(ti.title) << "\","
                   << "\"artist\":\"" << jesc(ti.artist) << "\","
                   << "\"album\":\"" << jesc(ti.album) << "\","
                   << "\"source\":\"" << jesc(ti.source) << "\"}";
                identityJson = ij.str();
            }
            // U5：album 参与实体键（album 空时逐字沿用旧键，兼容既有缓存）。
            const std::string eidTrack = rta::meta::summary_track_entity_id(
                trackTitle, trackArtist, trackAlbum);
            const MetaSettings msT = meta_settings_load();
            if (!msT.summary) {
                return "{\"ok\":false,\"error\":\"未开启在线资料整理\",\"summaryEnabled\":false,"
                       "\"summaryKind\":\"track\",\"summaryCached\":false}";
            }
            const std::string metabaseT = path_in_exe_dir("rlplayer-meta");
            // 1.1.5-beta2：v3/v4/v5 摘要在归属语义变更前生成，不再拿来当 stale 显示。
            rta::meta::SummaryResult staleT;
            bool haveStaleT = false;
            if (!refresh) {
                rta::meta::SummaryResult cached;
                std::string cErr;
                if (rta::meta::summary_load_cache(metabaseT, eidTrack, lang, cached, &cErr) && cached.ok) {
                    if (!rta::meta::summary_is_expired(cached)) {
                        cached.from_cache = true;
                        return summary_with_extra(
                            summary_json_with_flags(cached, "track", true), identityJson);
                    }
                    if (cached.cache_ver >= rta::meta::kSummaryCacheVer) {
                        haveStaleT = true;
                        staleT = cached;
                    }
                }
            }
            rta::meta::RetrievalOptions ropts;
            ropts.metabase = metabaseT;
            ropts.refresh = refresh;
            ropts.timeout_ms = 25000;
            ropts.album = trackAlbum;
            if (!genre.empty()) ropts.album_tags.push_back({ "genre", genre });
            ropts.llm_cfg = rta::meta::llm_config_load(llm_conf_path());
            const std::string jobKey = eidTrack + "|" + lang;
            long long elapsedMs = 0;
            {
                std::lock_guard<std::mutex> lk(g_summ_mu);
                const long long now = (long long)std::time(nullptr);
                for (auto it = g_summ_jobs.begin(); it != g_summ_jobs.end();) {
                    if (it->second.done && it->second.finished_at > 0 && now - it->second.finished_at > 600)
                        it = g_summ_jobs.erase(it);
                    else ++it;
                }
                auto it = g_summ_jobs.find(jobKey);
                if (it != g_summ_jobs.end() && it->second.done) {
                    std::string body = it->second.body;
                    g_summ_jobs.erase(it);
                    return summary_with_extra(body, identityJson);
                }
                if (it == g_summ_jobs.end() || !it->second.running) {
                    SummaryJob job;
                    job.running = true;
                    job.started_at = now;
                    g_summ_jobs[jobKey] = job;
                    play_log("SUMMARY generate(async) kind=track name=" + name +
                             (haveStaleT ? " stale-refresh=1" : ""));
                    summary_job_start_fn(jobKey, "track", name,
                        [trackTitle, trackArtist, lang, ropts]() {
                            return rta::meta::retrieval_fetch_track(trackTitle, trackArtist, lang, ropts);
                        });
                }
                if (haveStaleT) {
                    auto jt = g_summ_jobs.find(jobKey);
                    if (jt != g_summ_jobs.end() && jt->second.started_at > 0)
                        elapsedMs = (now - jt->second.started_at) * 1000;
                    staleT.from_cache = true;
                    play_log("SUMMARY stale-served kind=track name=" + name + " eid=" + eidTrack);
                    return summary_with_extra(
                        summary_json_with_flags(staleT, "track", true, true), identityJson);
                }
            }
            return summary_with_extra(summary_pending_json("track", elapsedMs), identityJson);
        }
        if (kindStr == "album") kindStr = "release";
        rta::meta::EntityKind ek = rta::meta::EntityKind::Person;
        if (!rta::meta::entity_kind_from_tag(kindStr, ek)) {
            return "{\"ok\":false,\"error\":\"未知实体类型: " + jesc(kindStr) + "\"}";
        }

        const MetaSettings ms = meta_settings_load();
        const std::string metabaseDir = path_in_exe_dir("rlplayer-meta");

        // 统一实体 ID：针对 Release 若带 artist 则纳入归一键，与 retrieval_fetch 保持完全一致
        const std::string eid = (!artist.empty() && ek == rta::meta::EntityKind::Release)
            ? rta::meta::entity_make_id("release", rta::meta::entity_norm(artist) + "\x1f" + rta::meta::entity_norm(name))
            : rta::meta::entity_id(ek, name);

        // 1. 开关关闭：拒绝（前端也不显示板块；不产生任何在线调用）
        if (!ms.summary) {
            return "{\"ok\":false,\"error\":\"未开启在线资料整理\",\"summaryEnabled\":false,"
                   "\"summaryKind\":\"" + jesc(kindStr) + "\",\"summaryCached\":false}";
        }

        // 2. 缓存命中（TTL 7 天）→ 直接返回，绝不再调 LLM（用户 261023-03 #2：生成后保存为缓存）
        // 2026-11-08（1.1.4-beta7 速度，stale-while-revalidate）：过期缓存秒回 + 后台刷新。
        // 旧行为：过期后本次请求直接 pending，用户干等 10~30s 重新生成。新行为：先返回过期内容
        //（summaryCached=true + summaryStale=true，语义诚实），后台重新生成并写回缓存。
        // 显式 refresh=1 不走这条（用户点了刷新就该拿到新结果，不能被旧缓存糊弄）。
        rta::meta::SummaryResult stale;
        bool haveStale = false;
        if (!refresh) {
            rta::meta::SummaryResult cached;
            std::string cache_err;
            if (rta::meta::summary_load_cache(metabaseDir, eid, lang, cached, &cache_err) && cached.ok) {
                if (!rta::meta::summary_is_expired(cached)) {
                    cached.from_cache = true;
                    play_log("SUMMARY cache-hit kind=" + kindStr + " name=" + name + " eid=" + eid);
                    return summary_json_with_flags(cached, kindStr, true);
                }
                if (cached.cache_ver >= rta::meta::kSummaryCacheVer) {
                    haveStale = true;
                    stale = cached;
                }
            }
        }

        // 3. 未命中（或显式 refresh）→ **后台生成**，handler 立即返回 pending，前端轮询。
        //    绝不在这条单线程 accept 路径里同步跑网络+LLM（否则整站卡死，见 summary_job_start 注释）。
        rta::meta::RetrievalOptions ropts;
        ropts.metabase = metabaseDir;
        ropts.artist = artist;
        ropts.album = album;              // 1.1.5-beta2：非 track 路径也透传（release 检索上下文）
        ropts.entity_id = eid;
        ropts.refresh = refresh;
        ropts.timeout_ms = 25000;
        ropts.llm_cfg = rta::meta::llm_config_load(llm_conf_path());   // 与设置页写的 key 同一份

        const std::string jobKey = eid + "|" + lang;
        long long elapsedMs = 0;
        {
            std::lock_guard<std::mutex> lk(g_summ_mu);
            // 清理 10 分钟前的陈旧任务，避免 map 无限增长（正常前端拿到结果就会取走）
            const long long now = (long long)std::time(nullptr);
            for (auto it = g_summ_jobs.begin(); it != g_summ_jobs.end();) {
                if (it->second.done && it->second.finished_at > 0 && now - it->second.finished_at > 600) {
                    it = g_summ_jobs.erase(it);
                } else ++it;
            }
            auto it = g_summ_jobs.find(jobKey);
            if (it != g_summ_jobs.end() && it->second.done) {
                std::string body = it->second.body;
                g_summ_jobs.erase(it);   // 一次性交付；下次直接命中磁盘缓存
                return body;
            }
            if (it == g_summ_jobs.end() || !it->second.running) {
                SummaryJob job;
                job.running = true;
                job.started_at = now;
                g_summ_jobs[jobKey] = job;
                play_log("SUMMARY generate(async) kind=" + kindStr + " name=" + name + " eid=" + eid +
                         (haveStale ? " stale-refresh=1" : ""));
                summary_job_start(jobKey, ek, name, lang, kindStr, ropts);
            }
            if (haveStale) {
                auto jt = g_summ_jobs.find(jobKey);
                if (jt != g_summ_jobs.end() && jt->second.started_at > 0)
                    elapsedMs = (now - jt->second.started_at) * 1000;
                stale.from_cache = true;
                play_log("SUMMARY stale-served kind=" + kindStr + " name=" + name + " eid=" + eid);
                return summary_json_with_flags(stale, kindStr, true, true);
            }
        }
        return summary_pending_json(kindStr, elapsedMs);
    }

    // ---------------- 资料层(P3④b Discogs L4 古典作品版本推荐): GET /api/entity/versions ----------------
    if (rq.path.rfind("/api/entity/versions", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::string kindStr = "work";
        std::string name;
        std::string composer;
        bool refresh = false;

        const size_t qpos = rq.path.find('?');
        if (qpos != std::string::npos) {
            std::istringstream is(rq.path.substr(qpos + 1));
            std::string tok;
            while (std::getline(is, tok, '&')) {
                const size_t eq = tok.find('=');
                if (eq == std::string::npos) continue;
                const std::string k = urlDecode(tok.substr(0, eq));
                const std::string v = urlDecode(tok.substr(eq + 1));
                if (k == "name" || k == "title") name = v;
                else if (k == "composer") composer = v;
                else if (k == "refresh") refresh = (v == "1" || v == "true");
                else if (k == "kind") kindStr = v;
            }
        }
        if (name.empty()) {
            return "{\"ok\":false,\"error\":\"未指定作品名称\"}";
        }

        rta::meta::DiscogsOptions dopts;
        dopts.metabase = path_in_exe_dir("rlplayer-meta");
        dopts.refresh = refresh;
        dopts.timeout_ms = 15000;

        const rta::meta::WorkVersionsResult wr = rta::meta::discogs_versions(name, composer, dopts);
        return rta::meta::work_versions_to_json(wr);
    }

    // ---------------- v3.3.11 单曲封面手动设置 / 恢复自动 ----------------
    // POST /api/cover/set?file=<路径>   body = 图片原始字节（≥1KB、可识别）
    // POST /api/cover/reset?file=<路径> 写 .source.json 的 reset 标记，下次读取回落自动封面
    // 两条都只接受曲库里真实存在的音频文件（与上游同口径，不认任意路径）。
    if (rq.path.rfind("/api/cover/set", 0) == 0 || rq.path.rfind("/api/cover/reset", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::string file;
        {
            // 2026-11-17：必须先按原始 query 的 & 截断**再** urlDecode。
            // 反过来会把 %26 解成 & 后再截断（Simon & Garfunkel 之类的路径被砍成 "Simon "）。
            const size_t q = rq.path.find("?file=");
            if (q != std::string::npos) {
                std::string raw = rq.path.substr(q + 6);
                const size_t ampRaw = raw.find('&');
                if (ampRaw != std::string::npos) raw = raw.substr(0, ampRaw);
                file = urlDecode(raw);
            }

        }
        std::error_code ec;
        if (file.empty() || !valid_utf8(file) || !fs::is_regular_file(fs::u8path(file), ec) || ec ||
            !rta::net::lib_is_audio(fs::u8path(file))) {
            return "{\"ok\":false,\"error\":\"只能为曲库中实际存在的音频文件设置封面\"}";
        }
        const std::string key = "track:" + rta::meta::MetaStore::hashOf(rta::net::lib_path_key(file));
        bool ok = false;
        if (rq.path.rfind("/api/cover/reset", 0) == 0) {
            const rta::cover::CoverPaths pp = rta::cover::cover_paths_in(cover_manual_dir(), key);
            fs::create_directories(fs::u8path(pp.dir), ec);
            const std::string manifest = "{\"version\":1,\"key\":\"" + key + "\",\"source\":\"reset\"}";
            std::error_code we;
            {
                std::ofstream f(fs::u8path(pp.jpg + ".source.json"), std::ios::binary | std::ios::trunc);
                if (f) { f.write(manifest.data(), (std::streamsize)manifest.size()); f.flush(); we = f.fail() ? std::make_error_code(std::errc::io_error) : we; }
            }
            ok = !we;
        } else {
            const std::vector<unsigned char> body(rq.body.begin(), rq.body.end());
            ok = body.size() >= 1024 && body.size() <= 24u * 1024u * 1024u &&
                 rta::cover::cover_looks_like_image(body) &&
                 cover_write_atomic(key, body, true).empty();
        }
        if (!ok) return "{\"ok\":false,\"error\":\"封面及来源提交失败；原记录保留\"}";
        return "{\"ok\":true}";
    }
    if (rq.path.rfind("/api/cover", 0) == 0) {
        std::string file;
        const size_t q = rq.path.find("?file=");
        if (q != std::string::npos) file = urlDecode(rq.path.substr(q + 6));
        if (!file.empty() && !valid_utf8(file)) {   // F1：get_cover/MetaStore 内部消费路径
            ct = "application/json; charset=utf-8";
            return utf8_path_reject(file);
        }
        std::string mime = "image/png";
        std::vector<unsigned char> bytes;
        // v3.3.11：本曲手动封面优先（/api/cover/set 写的就是这里）。
        // 有 reset 标记（.source.json source=reset）时跳过手动封面，回落自动封面链。
        if (!file.empty()) {
            const std::string trackKey =
                "track:" + rta::meta::MetaStore::hashOf(rta::net::lib_path_key(file));
            const rta::cover::CoverPaths mp = rta::cover::cover_paths_in(cover_manual_dir(), trackKey);
            std::error_code mec;
            const bool resetDeclared = fs::exists(fs::u8path(mp.jpg + ".source.json"), mec);
            std::vector<unsigned char> mb;
            if (!resetDeclared && rta::cover::cover_read_cached_in(cover_manual_dir(), trackKey, mb) &&
                !mb.empty()) {
                bytes.swap(mb);
                mime = cover_mime_of(bytes);
                rta::net::webui_set_cache_control("public, max-age=3600");
                return std::string(bytes.begin(), bytes.end());
            }
        }
        if (!file.empty()) bytes = rta::audio::get_cover(file, mime);
        // 内嵌/本地图片读取失败(≤128B = get_cover 的占位 PNG)→ MetaStore 缓存封面兜底
        if (file.empty() || bytes.size() <= 128) {
            std::vector<unsigned char> mb;
            std::string mm;
            if (!file.empty() && rta::meta::MetaStore::instance().cover(file, mb, mm) && !mb.empty()) {
                bytes = std::move(mb);
                mime = mm;
            }
        }
        // 2026-11-08（1.1.4-beta7 #2）：单曲没有自己的封面 → 回退到所属专辑封面。
        // 用户反馈「没有封面的歌整块空白，但同专辑明明有封面」。与 /api/meta 的 hasCover
        // 同口径（那边负责让前端愿意发这个请求），不联网、不写用户数据。
        if (!file.empty() && bytes.size() <= 128) {
            std::vector<unsigned char> ab;
            std::string am, asrc;
            if (cover_track_album_fallback(file, ab, am, &asrc) && !ab.empty()) {
                play_log("COVERALBUMFALLBACK file=" + file + " src=" + asrc +
                         " bytes=" + std::to_string((long long)ab.size()));
                bytes = std::move(ab);
                mime = am;
            }
        }
        ct = mime;
        // 2026-11-08（beta7 #3 / beta8）：单曲封面 URL 只含文件路径，文件可能被写回替换或
        // 后来补上封面 ⟹ 用中短缓存（1h）而不是 immutable；占位图（≤128B）不缓存。
        rta::net::webui_set_cache_control(bytes.size() > 128 ? "public, max-age=3600" : "no-store");
        return std::string(bytes.begin(), bytes.end());
    }

    if (rq.path.rfind("/api/shuffle", 0) == 0) {
        ct = "application/json; charset=utf-8";
        int on = 1;
        const size_t q = rq.path.find("?on=");
        if (q != std::string::npos) on = atoi(rq.path.c_str() + q + 4);
        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            // R-4：shuffle 不再是独立字段，而是 mode 的派生写入口
            //   on  → mode=3（随机）
            //   off → mode=0（顺序）—— 与旧行为一致：关随机后回到不循环的顺序播放
            queue_set_mode_locked(on != 0 ? 3 : 0);
        }
        queue_save();
        return std::string("{\"ok\":true,\"shuffle\":") + (on ? "true" : "false") + "}";
    }
    // ---------------- 整列替换队列（#5 播放全部 / 具名队列播放共用）----------------
    // POST /api/queue/set  body: files=<urlencoded>，值为多行文本，每行一项：
    //   普通曲目 = <路径>；CUE 分轨 = <路径><TAB><cs><TAB><ce>（与 rlplayer-playlist.txt 同格式）
    if (rq.path.rfind("/api/queue/set", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::string files;
        bool requireStopped = false;
        {
            const size_t qpos = rq.path.find('?');
            if (qpos != std::string::npos) {
                std::istringstream qs(rq.path.substr(qpos + 1));
                std::string tok;
                while (std::getline(qs, tok, '&')) {
                    const size_t e = tok.find('=');
                    if (e == std::string::npos) continue;
                    if (urlDecode(tok.substr(0, e)) == "require_stopped") {
                        const std::string v = urlDecode(tok.substr(e + 1));
                        requireStopped = (v == "1" || v == "true");
                    }
                }
            }
        }
        {
            std::istringstream is(rq.body);
            std::string tok;
            while (std::getline(is, tok, '&')) {
                const size_t e = tok.find('=');
                if (e == std::string::npos) continue;
                const std::string k = urlDecode(tok.substr(0, e));
                const std::string v = urlDecode(tok.substr(e + 1));
                if (k == "files") files = v;
                else if (k == "require_stopped") requireStopped = (v == "1" || v == "true");
            }
        }
        std::vector<QItem> items;
        {
            std::istringstream ls(files);
            std::string line;
            while (std::getline(ls, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                items.push_back(item_from_line(line));
            }
        }
        if (items.empty()) return "{\"ok\":false,\"error\":\"曲目列表为空\"}";
        for (const auto& it : items)
            if (!valid_utf8(it.path)) return utf8_path_reject(it.path);
        size_t cnt = 0;
        {
            std::unique_lock<std::mutex> ctlLk(ps.ctlMtx, std::defer_lock);
            if (requireStopped) {
                ctlLk.lock();
                if (ps.playing.load() || g_upnpPlayer.load() ||
                    rta::net::CastManager::instance().get_state().running) {
                    return "{\"ok\":false,\"error\":\"请先停止播放，再替换队列。\"}";
                }
            }
            std::lock_guard<std::mutex> lk(g_q.mtx);
            g_q.items = std::move(items);
            g_q.index = 0;
            g_q.sqPending = false;
            g_q.sqPendingIndex = 0;
            if (g_q.shuffle_of()) g_q.base = g_q.items;
            else g_q.base.clear();
            g_q.sortBase.clear();
            cnt = g_q.items.size();
        }
        queue_save();
        return "{\"ok\":true,\"count\":" + std::to_string(cnt) + "}";
    }
    if (rq.path.rfind("/api/queue", 0) == 0) {
        ct = "application/json; charset=utf-8";
        const bool wantMeta = rq.path.find("meta=1") != std::string::npos;
        std::vector<QItem> items;
        size_t index = 0;
        int mode = 0;
        bool shuffle = false;
        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            items = g_q.items;
            index = g_q.index;
            mode = g_q.mode;
            shuffle = g_q.shuffle_of();
        }
        std::map<std::string, rta::net::LibTrack> meta;
        if (wantMeta && !items.empty()) {
            std::set<std::string> want;
            for (const auto& it : items) want.insert(rta::net::lib_path_key(it.path));
            auto& lib = rta::net::Library::instance();
            const size_t nt = lib.trackCount();
            for (size_t i = 0; i < nt; ++i) {
                rta::net::LibTrack t;
                if (!lib.trackAt(i, t)) continue;
                const std::string k = rta::net::lib_path_key(t.path);
                if (!want.count(k)) continue;
                meta.emplace(k, std::move(t));
                if (meta.size() >= want.size()) break;
            }
        }
        std::ostringstream j;
        j << "{\"ok\":true,\"index\":" << index
          << ",\"repeat\":" << ((mode == 1) ? 1 : (mode == 2) ? 2 : 0)
          << ",\"shuffle\":" << (shuffle ? "true" : "false")
          << ",\"mode\":" << mode << ",\"items\":[";
        for (size_t i = 0; i < items.size(); ++i) {
            if (i) j << ",";
            j << "\"" << jesc(items[i].path) << "\"";
        }
        j << "],\"cues\":[";
        for (size_t i = 0; i < items.size(); ++i) {
            if (i) j << ",";
            j << "[" << items[i].cs << "," << items[i].ce << "]";
        }
        j << "]";
        if (wantMeta) {
            j << ",\"metas\":[";
            for (size_t i = 0; i < items.size(); ++i) {
                if (i) j << ",";
                std::string t, a, al;
                int y = 0;
                double d = 0.0;
                const bool isCue = items[i].isCue() && items[i].ce > items[i].cs;
                if (isCue) d = items[i].ce - items[i].cs;
                auto f = meta.find(rta::net::lib_path_key(items[i].path));
                if (f != meta.end()) {
                    t = f->second.title;
                    a = f->second.artist;
                    al = f->second.album;
                    y = f->second.year;
                    if (!isCue) d = f->second.duration;
                }
                j << "{\"t\":\"" << jesc(t) << "\",\"a\":\"" << jesc(a)
                  << "\",\"al\":\"" << jesc(al) << "\",\"d\":" << d << ",\"y\":" << y << "}";
            }
            j << "]";
        }
        j << "}";
        return j.str();
    }

    if (rq.path.rfind("/api/clear", 0) == 0) {
        ct = "application/json; charset=utf-8";
        g_upnpQueueActive.store(false);
        g_upnpPlayer.store(false);
        ps.stopJoin();          // 原子停线程（并发请求下不再撞 thread 赋值 terminate）
        ps.playing.store(false);
        ps.paused.store(false);
        // 清空队列同时结束投放会话（否则渲染器还会继续播上一首）
        if (rta::net::CastManager::instance().get_state().running)
            rta::net::CastManager::instance().stop();
        set_active_cast_dev("");
        {
            std::lock_guard<std::mutex> lk(g_lastEndMx);
            g_lastEnd.isPosZeroNoErr = false;
        }
        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            g_q.items.clear();
            g_q.index = 0;
            g_q.sqPending = false;
            g_q.sqPendingIndex = 0;
            g_q.base.clear();
            g_q.sortBase.clear();
        }
        queue_save();
        return "{\"ok\":true}";
    }

    // 兼容端点：/api/repeat（0=关 1=列表循环 2=单曲循环）⟹ 派生写 mode
    if (rq.path.rfind("/api/repeat", 0) == 0) {
        ct = "application/json; charset=utf-8";
        PlayParams p = parseForm(rq.body);
        int old = atoi(p.rate.c_str());
        if (old < 0 || old > 2) old = 0;
        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            queue_set_mode_locked(old);
        }
        queue_save();
        return std::string("{\"ok\":true,\"repeat\":") + std::to_string(old) + "}";
    }

    if (rq.path.rfind("/api/skip", 0) == 0) {
        // ?dir=1 下一首，?dir=-1 上一首
        ct = "application/json; charset=utf-8";
        int dir = 1;
        const size_t q = rq.path.find("?dir=");
        if (q != std::string::npos) dir = atoi(rq.path.c_str() + q + 5);

        g_upnpQueueActive.store(false);
        g_upnpPlayer.store(false);
        ps.stopJoin();          // 原子停线程

        PlayParams p = next_track_params(params_snapshot());   // 手动跳曲同样用最新设置
        size_t target = 0;
        QItem targetItem;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lk(g_q.mtx);
            g_q.sqPending = false;
            g_q.sqPendingIndex = 0;
            if (g_q.items.empty()) return "{\"ok\":false,\"error\":\"队列为空\"}";
            if (dir > 0) {
                if (g_q.index + 1 < g_q.items.size()) {
                    target = g_q.index + 1;
                    ok = true;
                } else if (g_q.mode == 3) {
                    // 随机模式手动"下一首"走到末首：与自动续播同一语义 —— 先重洗再回第一首。
                    // 旧实现直接跳回第 0 首、沿用上一轮顺序（且第 0 首可能正是刚播完的）⟹
                    // 手动与自动两种推进在边界上行为不一致，用户听到的就是"随机坏了"。
                    queue_shuffle_locked(g_q.index);
                    target = 0;
                    ok = true;
                } else if (g_q.mode != 0) { target = 0; ok = true; }   // 列表循环可回绕
            } else {
                if (g_q.index > 0) { target = g_q.index - 1; ok = true; }
                else if (g_q.mode != 0) { target = g_q.items.size() - 1; ok = true; }
            }
            if (ok && target < g_q.items.size()) {
                g_q.index = target;
                targetItem = g_q.items[target];
            }
        }
        if (!ok) return "{\"ok\":false,\"error\":\"已到队列边界\"}";
        queue_save();
        ps.played.store(0);
        ps.total.store(0);
        // 后端 = UPnP / DLNA：切歌同样转交投放会话（停旧会话 → 起新会话），
        // 保证底栏「下一首 / 上一首」在投放模式下行为与本地播放一致。
        if (p.backend == "upnp") {
            if (targetItem.cs >= 0.0) {
                const std::string cerr = "UPnP 投放不支持 CUE 分轨（渲染器只能播整个文件），请切到本地后端";
                if (rta::net::CastManager::instance().get_state().running)
                    rta::net::CastManager::instance().stop();
                upnp_mark_player_state(targetItem.path, false, cerr, p.upnpDev);
                ps.playing.store(false);
                ps.paused.store(false);
                g_upnpQueueActive.store(false);
                g_upnpPlayer.store(false);
                return std::string("{\"ok\":false,\"error\":\"") + jesc(cerr) + "\"}";
            }
            std::string err;
            if (!upnp_start_track(p, targetItem.path, err)) {
                upnp_mark_player_state(targetItem.path, false, err, p.upnpDev);
                ps.playing.store(false);
                ps.paused.store(false);
                g_upnpQueueActive.store(false);
                g_upnpPlayer.store(false);
                return std::string("{\"ok\":false,\"error\":\"") + jesc(err) + "\"}";
            }
            g_upnpPlayer.store(true);
            g_upnpQueueActive.store(true);
            upnp_note_started(targetItem.path, p.upnpDev);
            ps.outRate = 0;
            ps.outBits = 0;
            ps.paused.store(false);
            ps.playing.store(true);
            ps.restart([p, target, rid=rta::diag::current_rid()] { rta::diag::ScopedRid diagRid(rid); upnp_queue_thread(p, target); });
            return "{\"ok\":true,\"index\":" + std::to_string(target) + ",\"upnp\":true}";
        }
        if (rta::net::CastManager::instance().get_state().running) {
            rta::net::CastManager::instance().stop();
            set_active_cast_dev("");
            play_log("CAST_STOP reason=skip-switch-to-local");
        }
        ps.playing.store(true);
        ps.restart([p, target] { return queue_thread(p, target); });
        return "{\"ok\":true,\"index\":" + std::to_string(target) + "}";
    }

    // ---------------- UPnP/DLNA 媒体投放（ROADMAP P5b）----------------
    // 2026-10-25：SSDP 协议栈已 POSIX 移植（src/net/upnp.h / upnp_control.h），
    // 四个子路由全部接真实 CastManager，不再有桩。
    if (rq.path.rfind("/api/cast", 0) == 0) {
        ct = "application/json; charset=utf-8";
        if (rq.path.rfind("/api/cast/devices", 0) == 0) {
            const bool forceRescan = (rq.path.find("scan=1") != std::string::npos ||
                                      rq.path.find("rescan=1") != std::string::npos);
            rta::net::UpnpDiscoverDiag ddiag;
            auto devs = rta::net::CastManager::instance().get_devices(forceRescan, &ddiag);
            std::string apDiag;
            const auto apDevs = rta::net::CastManager::instance().get_airplay_devices(forceRescan, &apDiag);
            cache_discovered_cast_devices(devs, apDevs);
            rta::diag::diag_emit("upnp.discovery",rta::diag::Stage::Upnp,
                devs.empty()?rta::diag::find_code("upnp.no_renderer"):nullptr,
                {{"devices",std::to_string(devs.size()),rta::diag::KvKind::Num},
                 {"sent",std::to_string(ddiag.msgs_sent),rta::diag::KvKind::Num},
                 {"replies",std::to_string(ddiag.replies),rta::diag::KvKind::Num},
                 {"airplay",std::to_string(apDevs.size()),rta::diag::KvKind::Num}});
            // 1.1.2：AirPlay 接收器与 UPnP 渲染器放进**同一个**"推送到设备"列表。
            // 前端用 location 当下拉 value，所以 AirPlay 也用 location 承载标识（airplay://host:port/id），
            // 这样不需要改 castDevValue()/castDevLabel() 的取值逻辑。
            const size_t nTotal = devs.size() + apDevs.size();
            std::ostringstream j;
            j << "{\"ok\":true,\"n\":" << nTotal << ",\"devices\":[";
            for (size_t i = 0; i < devs.size(); ++i) {
                if (i) j << ",";
                // WebUI 的 castDevValue() 取 location 作为下拉 value（直连描述 URL 比按名字匹配可靠），
                // castDevLabel() 读 friendlyName + model；npPickCastDevice 读 friendlyName/name/host/model。
                j << "{\"name\":\"" << jesc(devs[i].name) << "\""
                  << ",\"friendlyName\":\"" << jesc(devs[i].name) << "\""
                  << ",\"model\":\"" << jesc(devs[i].model) << "\""
                  << ",\"host\":\"" << jesc(devs[i].host) << "\""
                  << ",\"port\":" << devs[i].port
                  << ",\"location\":\"" << jesc(devs[i].location) << "\""
                  << ",\"controlUrl\":\"" << jesc(devs[i].av_transport_url()) << "\""
                  << ",\"avTransportUrl\":\"" << jesc(devs[i].av_transport_url()) << "\""
                  << ",\"connectionManagerUrl\":\"" << jesc(devs[i].connection_manager_url()) << "\""
                  << ",\"hasAVTransport\":" << (!devs[i].control.empty() ? "true" : "false")
                  << ",\"kind\":\"upnp\""
                  << "}";
            }
            for (size_t i = 0; i < apDevs.size(); ++i) {
                if (!devs.empty() || i) j << ",";
                const auto& a = apDevs[i];
                // 模型串只写**事实**（协议/采样率/是否要求加密），不写"高保真"这类营销词。
                std::string model = std::string("AirPlay") + (a.model.empty() ? "" : (" · " + a.model)) +
                                    " · " + std::to_string(a.sampleRate) + " Hz/" +
                                    std::to_string(a.sampleSize) + " bit";
                if (a.needsEncryption) model += " · 需加密(暂不支持)";
                if (a.password) model += " · 需密码(暂不支持)";
                if (!a.supportsAlac) model += " · 未声明 ALAC(暂不支持)";
                const std::string endpointHost = a.host.find(':') == std::string::npos ? a.host : "[" + a.host + "]";
                j << "{\"name\":\"" << jesc(a.name) << "\""
                  << ",\"friendlyName\":\"" << jesc(a.name) << "\""
                  << ",\"model\":\"" << jesc(model) << "\""
                  << ",\"host\":\"" << jesc(a.host) << "\""
                  << ",\"port\":" << a.port
                  // 只用 host:port 作为标识：id 里带空格/中文，经表单往返容易变形；
                  // 同一地址上本来也只可能有一个接收器，host:port 足够稳定且可比较。
                  << ",\"location\":\"airplay://" << jesc(endpointHost) << ":" << a.port << "\""
                  << ",\"kind\":\"airplay\""
                  << ",\"needsEncryption\":" << (a.needsEncryption ? "true" : "false")
                  << ",\"hasPublicKey\":" << (a.hasPublicKey ? "true" : "false")
                  << ",\"supportsPlaintext\":" << (a.supportsPlaintext ? "true" : "false")
                  << ",\"supportsAlac\":" << (a.supportsAlac ? "true" : "false")
                  << ",\"password\":" << (a.password ? "true" : "false")
                  << ",\"hasAVTransport\":true"
                  << "}";
            }
            // diag/hint：空列表必须能说清"为什么"。字段名与 /api/upnp 保持一致。
            j << "],\"diag\":{\"ifaces\":" << ddiag.ifaces_tried
              << ",\"sent\":" << ddiag.msgs_sent
              << ",\"multicastSent\":" << ddiag.multicast_sent
              << ",\"broadcastSent\":" << ddiag.broadcast_sent
              << ",\"sendFailed\":" << ddiag.send_failed
              << ",\"replies\":" << ddiag.replies
              << ",\"describeFailed\":" << ddiag.describe_failed
              << ",\"note\":\"" << jesc(ddiag.note) << "\"}";
            if (nTotal == 0) {
                std::string hint = upnp_empty_hint(ddiag);
                if (!apDiag.empty()) hint += "；AirPlay：" + apDiag;
                j << ",\"hint\":\"" << jesc(hint) << "\"";
            }
            j << ",\"airplayDiag\":\"" << jesc(apDiag) << "\"";
            j << "}";
            return j.str();
        }
        if (rq.path.rfind("/api/cast/state", 0) == 0) {
            auto st = rta::net::CastManager::instance().get_state();
            const auto castDec = current_cast_upsample_from_conf();
            const bool castForceEff = castDec.applyUpsample && (conf_get("cast_upsample_force", "0") == "1");
            // 英文界面：error 按当前 lang 选择（英文缺失时**回落中文**，绝不给空串 ——
            // 前端就是拿 st.error 直接显示到投放面板上的：src/net/ui_script.h 的
            // updateCastStateUi → errEl.textContent = st.error）。errorZh 保留中文真相
            // 供日志/诊断/其它消费者使用，errorEn 是同一事实的英文原文。
            // 失败显现逻辑本身没动：phase/error 何时写、写什么，仍由 cast_service 的 worker 决定，
            // 这里只决定"这一条用哪种语言显示"。
            const bool langEn = ui_lang_en();
            const std::string errShown = (langEn && !st.errorEn.empty()) ? st.errorEn : st.error;
            std::ostringstream j;
            j << "{\"ok\":true"
              << ",\"running\":" << (st.running ? "true" : "false")
              << ",\"device\":\"" << jesc(st.device) << "\""
              << ",\"sourceFile\":\"" << jesc(st.sourceFile) << "\""
              << ",\"servePort\":" << st.servePort
              << ",\"phase\":\"" << jesc(st.phase) << "\""
              << ",\"positionSec\":" << st.positionSec
              << ",\"transportState\":\"" << jesc(st.transportState) << "\""
              << ",\"servedBytes\":" << st.servedBytes
              << ",\"requestCount\":" << st.requestCount
              << ",\"rateMatch\":\"" << jesc(st.rateMatch) << "\""
              << ",\"warning\":\"" << jesc(st.warning) << "\""
              << ",\"error\":\"" << jesc(errShown) << "\""
              << ",\"errorZh\":\"" << jesc(st.error) << "\""
              << ",\"errorEn\":\"" << jesc(st.errorEn) << "\""
              << ",\"lang\":\"" << (langEn ? "en" : "zh") << "\""
              // 261024-01 #9：后端 = UPnP 时播放器底栏的进度/时长/格式/暂停也取这份数据
              //（一条会话、一个状态源，避免底栏与投放面板各显示一套进度）
              << ",\"durationSec\":" << st.durationSec
              << ",\"sampleRate\":" << st.sampleRate
              << ",\"bits\":" << st.bits
              << ",\"paused\":" << (st.paused ? "true" : "false")
              << ",\"volumeSupported\":" << (st.volumeSupported ? "true" : "false")
              << ",\"currentVolume\":" << st.currentVolume
              << ",\"lastVolumeError\":\"" << jesc(st.lastVolumeError) << "\""
              << ",\"upsampleApplied\":" << (st.upsampleApplied ? "true" : "false")
              << ",\"upsampleForced\":" << (st.upsampleForced ? "true" : "false")
              << ",\"castUpsampleForce\":" << (castForceEff ? "true" : "false")
              << ",\"castRateFamilyPolicy\":\"" << jesc(st.rateFamilyPolicy.empty() ? castDec.policyName : st.rateFamilyPolicy) << "\""
              << ",\"castCrossFamily\":" << (st.crossFamily ? "true" : "false")
              << ",\"servedRate\":" << st.servedRate
              << ",\"servedFilter\":\"" << jesc(st.servedFilter) << "\""
              << ",\"servedBits\":" << st.servedBits
              << ",\"upsampleNote\":\"" << jesc(st.upsampleNote) << "\""
              << ",\"upsampleNoteEn\":\"" << jesc(st.upsampleNoteEn) << "\""
              << ",\"prepPercent\":" << st.prepPercent
              << ",\"prepFramesTotal\":" << st.prepFramesTotal
              << ",\"prepFramesDone\":" << st.prepFramesDone
              << ",\"castUpsample\":" << (castDec.applyUpsample ? "true" : "false")
              << ",\"castUpsampleFollowsPlayback\":true"
              << ",\"castCeiling\":" << get_cast_upsample_ceiling()
              << ",\"resampled\":" << (st.resampled ? "true" : "false")
              << "}";
            return j.str();
        }
        if (rq.path.rfind("/api/cast/start", 0) == 0) {
            if (rq.method != "POST") return "{\"ok\":false,\"error\":\"Method Not Allowed\"}";
            rta::net::CastStartParams p;
            p.gpuVendor.clear();
            double initialVolDb = 1.0;
            bool hasInitialVol = false;
            // body 同时支持 JSON 与 k=v&k=v（照历史实现；WebUI 用空 body 表单风格）
            if (!rq.body.empty() && rq.body.front() == '{') {
                auto j = rta::net::json_parse(rq.body);
                if (j.has("dev")) p.dev = j["dev"].s();
                if (j.has("file")) p.file = j["file"].s();
                if (j.has("port")) p.port = (uint16_t)j["port"].n();
                if (j.has("rate")) p.rate = (uint32_t)j["rate"].n();
                if (j.has("bits")) p.bits = (int)j["bits"].n();
                if (j.has("seconds")) p.seconds = j["seconds"].n();
                if (j.has("dop")) p.dop = (j["dop"].type == rta::net::Json::Bool) ? j["dop"].b : (j["dop"].n() != 0.0);
                if (j.has("volume")) { initialVolDb = j["volume"].n(); hasInitialVol = true; }
                else if (j.has("volDb")) { initialVolDb = j["volDb"].n(); hasInitialVol = true; }
                if (j.has("applyUpsample")) p.applyUpsample = (j["applyUpsample"].type == rta::net::Json::Bool) ? j["applyUpsample"].b : (j["applyUpsample"].n() != 0.0);
                if (j.has("ceilingRate")) p.ceilingRate = (uint32_t)j["ceilingRate"].n();
                if (j.has("filterName")) p.filterName = j["filterName"].s();
                if (j.has("filterNx")) p.filterNx = j["filterNx"].s();
                if (j.has("requestedRate")) p.requestedRate = j["requestedRate"].s();
                if (j.has("rateFamilyPolicy")) p.rateFamilyPolicy = j["rateFamilyPolicy"].s();
                if (j.has("gpuvendor")) p.gpuVendor = j["gpuvendor"].s();
                else if (j.has("gpuVendor")) p.gpuVendor = j["gpuVendor"].s();
            } else {
                std::istringstream is(rq.body);
                std::string tok;
                while (std::getline(is, tok, '&')) {
                    size_t eq = tok.find('=');
                    if (eq == std::string::npos) continue;
                    std::string k = urlDecode(tok.substr(0, eq));
                    std::string v = urlDecode(tok.substr(eq + 1));
                    if (k == "dev") p.dev = v;
                    else if (k == "file") p.file = v;
                    else if (k == "port") p.port = (uint16_t)std::atoi(v.c_str());
                    else if (k == "rate") p.rate = (uint32_t)std::strtoul(v.c_str(), nullptr, 10);
                    else if (k == "bits") p.bits = std::atoi(v.c_str());
                    else if (k == "seconds") p.seconds = std::atof(v.c_str());
                    else if (k == "dop") p.dop = (v == "1" || v == "true");
                    else if (k == "volume" || k == "volDb") { initialVolDb = std::atof(v.c_str()); hasInitialVol = true; }
                    else if (k == "applyUpsample") p.applyUpsample = (v == "1" || v == "true");
                    else if (k == "ceilingRate") p.ceilingRate = (uint32_t)std::strtoul(v.c_str(), nullptr, 10);
                    else if (k == "filterName") p.filterName = v;
                    else if (k == "filterNx") p.filterNx = v;
                    else if (k == "requestedRate") p.requestedRate = v;
                    else if (k == "rateFamilyPolicy") p.rateFamilyPolicy = v;
                    else if (k == "gpuvendor" || k == "gpuVendor") p.gpuVendor = v;
                }
            }
            if (p.port == 0) p.port = 8912;
            const auto castDec = current_cast_upsample_from_conf();
            // 投放升频跟随播放方式/升频开关，独立的 cast_upsample 不再能反向覆盖
            p.applyUpsample = castDec.applyUpsample;
            if (p.ceilingRate == 0 || p.ceilingRate == 192000) {
                p.ceilingRate = get_cast_upsample_ceiling();
            }
            if (p.filterName.empty()) {
                p.filterName = castDec.filterName;
            }
            if (p.filterNx.empty()) {
                p.filterNx = castDec.filterNx;
            }
            if (p.requestedRate.empty()) {
                p.requestedRate = castDec.requestedRate;
            } else if (castDec.applyUpsample && is_src_or_follow_rate(p.requestedRate) &&
                       parse_dsd_setting(conf_get("dsd", "0")).level >= 64) {
                p.requestedRate = castDec.requestedRate;
            }
            p.forceUpsampleRate = p.applyUpsample && (p.forceUpsampleRate || conf_get("cast_upsample_force", "0") == "1");
            p.rateFamilyPolicy = castDec.policyName;   // 与播放设置一致，请求体不能反向覆盖
            p.gpuVendor = rta::dsp::normalize_gpu_vendor(
                p.gpuVendor.empty() ? conf_get("gpuvendor", "auto") : p.gpuVendor);
            // 一条会话原则（261024-01 #9）：手动「开始投放」先停本地播放，
            // 避免本机声卡与网络渲染器同时出声；播放器状态交给投放会话接管前先清零。
            g_upnpQueueActive.store(false);
            g_upnpPlayer.store(false);
            ps.stopJoin();      // 原子停线程
            ps.playing.store(false);
            ps.paused.store(false);
            const double chosenInitialDb = hasInitialVol ? initialVolDb : ps.volDb.load();
            p.initialVolumeDb = std::isfinite(chosenInitialDb) ? std::clamp(chosenInitialDb, -144.0, 0.0) : -20.0;
            rta::net::CastManager::instance().stop();
            auto res = rta::net::CastManager::instance().start(p);
            if (!res.ok) {
                set_active_cast_dev("");
                // 铁律：不假装成功 —— 真实原因原样透给前端
                return "{\"ok\":false,\"error\":\"" + jesc(res.error) + "\"}";
            }
            set_active_cast_dev(p.dev);
            g_upnpPlayer.store(true);
            g_upnpQueueActive.store(true);
            upnp_note_started(p.file, p.dev);
            if (hasInitialVol && initialVolDb <= 0.0) {
                rta::net::CastManager::instance().set_volume_db(initialVolDb);
            } else if (ps.volDb.load() <= 0.0) {
                rta::net::CastManager::instance().set_volume_db(ps.volDb.load());
            }
            ps.paused.store(false);
            ps.playing.store(true);
            PlayParams pp = params_snapshot();
            pp.upnpDev = p.dev;
            pp.file = p.file;
            pp.backend = "upnp";
            size_t qIndex = 0;
            {
                std::lock_guard<std::mutex> lk(g_q.mtx);
                qIndex = g_q.index;
            }
            ps.restart([pp, qIndex, rid=rta::diag::current_rid()] {
                rta::diag::ScopedRid diagRid(rid);
                upnp_queue_thread(pp, qIndex);
            });
            return "{\"ok\":true,\"started\":true,\"phase\":\"discovering\"}";
        }
        if (rq.path.rfind("/api/cast/stop", 0) == 0) {
            g_upnpQueueActive.store(false);
            g_upnpPlayer.store(false);
            ps.stopJoin();
            rta::net::CastManager::instance().stop();
            set_active_cast_dev("");
            ps.playing.store(false);
            ps.paused.store(false);
            return "{\"ok\":true,\"stopped\":true}";
        }
        return "{\"ok\":false,\"error\":\"未知的投放 API 路径\"}";
    }

    // ---------------- NAA 端点自动发现（261024-01 #11）----------------
    // 用户原话：「NAA 端点（host:port）这个选项不应该出现啊，应该是自动获取的啊」。
    // 异步扫描（tools/naa_discover.h）：先返回 scanning=true，前端 700ms 轮询；
    // 扫描完成后 30 秒内复用结果（?refresh=1 强制重扫）。
    if (rq.path.rfind("/api/naa", 0) == 0) {
        ct = "application/json; charset=utf-8";
        if (rq.path.rfind("/api/naa/discover", 0) == 0) {
            const bool force = (rq.path.find("refresh=1") != std::string::npos);
            return naa_discover_json(force);
        }
        return "{\"ok\":false,\"error\":\"未知的 NAA API 路径\"}";
    }

    if (rq.path.rfind("/api/upnp", 0) == 0) {
        ct = "application/json; charset=utf-8";
        // 2026-10-23（用户 261023-04 #11）：多网卡逐卡发 M-SEARCH + 诊断信息，
        // 并且在 JSON 里把"为什么没搜到"如实说出来（组播被代理/防火墙/AP 隔离拦截是最常见原因）。
        // 2026-10-25：macOS 侧 upnp.h 已 POSIX 移植，走同一份实现。
        rta::net::UpnpDiscoverDiag diag;
        const auto devs = rta::net::upnp_discover(1800, &diag);
        cache_discovered_cast_devices(devs, {});
        std::ostringstream j;
        j << "{\"ok\":true,\"n\":" << devs.size() << ",\"devices\":[";
        for (size_t i = 0; i < devs.size(); ++i) {
            if (i) j << ",";
            // WebUI（discoverDlna / bUpnp）读 name / model / host / port / loc
            j << "{\"name\":\"" << jesc(devs[i].name) << "\""
              << ",\"friendlyName\":\"" << jesc(devs[i].name) << "\""
              << ",\"model\":\"" << jesc(devs[i].model) << "\""
              << ",\"host\":\"" << jesc(devs[i].host) << "\""
              << ",\"port\":" << devs[i].port
              << ",\"loc\":\"" << jesc(devs[i].location) << "\""
              << ",\"location\":\"" << jesc(devs[i].location) << "\""
              << ",\"udn\":\"" << jesc(devs[i].udn) << "\""
              << "}";
        }
        j << "],\"diag\":{\"ifaces\":" << diag.ifaces_tried
          << ",\"sent\":" << diag.msgs_sent
          << ",\"multicastSent\":" << diag.multicast_sent
          << ",\"broadcastSent\":" << diag.broadcast_sent
          << ",\"sendFailed\":" << diag.send_failed
          << ",\"replies\":" << diag.replies
          << ",\"describeFailed\":" << diag.describe_failed
          << ",\"note\":\"" << jesc(diag.note) << "\"}";
        if (devs.empty()) {
            j << ",\"hint\":\"" << jesc(upnp_empty_hint(diag)) << "\"";
        }
        j << "}";
        return j.str();
    }
    // 2026-10-27（用户 261027-06 P1）：模型列表。必须排在既有 /api/llm 前缀处理之前 ——
    // 它是只读 GET，且要在「没配 key / 断网 / 网关 404」时仍然回 200 + ok:false（设置页优雅降级）。
    if (rq.path.rfind("/api/llm/models", 0) == 0) {
        ct = "application/json; charset=utf-8";
        return llm_models_json(rq.path);
    }

    // ---------------- DeepSeek API Key（2026-10-22 功能4）----------------
    // ★ 不并入 /api/settings：那个端点写 rlplayer-settings.conf（整文件重写），
    //   key 混进去会被诊断包 / 导出 / 同步顺手带走，而且 POST 白名单里也不该有它。
    //   本端点单独写 rlplayer-llm.conf，且 GET 只回掩码。
    if (rq.path.rfind("/api/llm", 0) == 0) {
        ct = "application/json; charset=utf-8";
        if (rq.path.rfind("/api/llm/models", 0) == 0) return llm_models_json(rq.path);
        if (rq.path.rfind("/api/llm/test", 0) == 0) {
            const auto config=rta::meta::llm_config_load(path_in_exe_dir("rlplayer-llm.conf"));
            if(config.apiKey.empty()) rta::diag::diag_emit("llm.config",rta::diag::Stage::Llm,rta::diag::find_code("llm.not_configured"),
                {{"key_present","false",rta::diag::KvKind::Bool}});
            return llm_test_json();
        }
        if (rq.method != "POST") return llm_status_json();

        std::map<std::string, std::string> f;
        {
            std::istringstream is(rq.body);
            std::string tok;
            while (std::getline(is, tok, (char)38)) {
                const size_t e = tok.find((char)61);
                if (e == std::string::npos) continue;
                f[urlDecode(tok.substr(0, e))] = urlDecode(tok.substr(e + 1));
            }
        }
        // 空 body 绝不落盘：GET/POST 撞车或前端 bug 时，整份配置不能被"空写"清掉。
        if (f.empty()) return "{\"ok\":false,\"error\":\"没有参数（拒绝空写入，避免误清空配置）\"}";
        const bool clear    = (f.count("clear") != 0) && (f["clear"] == "1" || f["clear"] == "true");
        const bool hasKey   = (f.count("key") != 0) && !f["key"].empty();
        const bool hasModel = (f.count("model") != 0) && !f["model"].empty();
        const bool hasBase  = (f.count("base_url") != 0) && !f["base_url"].empty();
        const bool hasCap   = (f.count("llmmonthlycap") != 0) || (f.count("monthly_cap") != 0);
        // 1.1.4-beta4：联网检索端点字段。search_provider 归一到三者之一（后端 ds_provider_of 兜底）；
        //   search_base_url 可为空（= 用厂商默认），search_key 可为空（= keyless）；
        //   "search_key_clear"=1 用于显式清除第三方 key（与 clear= 清 LLM key 分开）。
        const bool hasProv  = (f.count("search_provider") != 0);
        const bool hasSBase = (f.count("search_base_url") != 0);
        const bool hasSKey  = (f.count("search_key") != 0);
        const bool sKeyClear = (f.count("search_key_clear") != 0) && f["search_key_clear"] == "1";
        if (!clear && !hasKey && !hasModel && !hasBase && !hasCap && !hasProv && !hasSBase && !hasSKey && !sKeyClear)
            return "{\"ok\":false,\"error\":\"没有可保存的字段\"}";
        if (hasKey && !llm_value_ok(f["key"], 512))
            return "{\"ok\":false,\"error\":\"API Key 格式不对（不允许空格/控制字符，最长 512）\"}";
        if (hasModel && !llm_value_ok(f["model"], 128))
            return "{\"ok\":false,\"error\":\"模型名格式不对\"}";
        if (hasBase && !llm_value_ok(f["base_url"], 512))
            return "{\"ok\":false,\"error\":\"base_url 格式不对\"}";
        if (hasSKey && !f["search_key"].empty() && !llm_value_ok(f["search_key"], 512))
            return "{\"ok\":false,\"error\":\"检索 Key 格式不对（不允许空格/控制字符，最长 512）\"}";
        // 自定义检索 base 只接受 http(s)（同 base_url 的 SSRF 面），补 scheme 由 ds_third_base 负责。
        if (hasSBase && !f["search_base_url"].empty()) {
            if (!llm_value_ok(f["search_base_url"], 512))
                return "{\"ok\":false,\"error\":\"检索地址格式不对（不允许空格/控制字符，最长 512）\"}";
            const std::string nb = rta::meta::llm_normalize_base(f["search_base_url"]);
            if (nb.rfind("http://", 0) != 0 && nb.rfind("https://", 0) != 0)
                return "{\"ok\":false,\"error\":\"检索地址只支持 http:// 或 https://\"}";
        }
        // 2026-11-07（1.1.4-beta3）：接口地址只接受 http(s)。缺 scheme 时 normalize 会补 https://，
        // 但 file:// / ftp:// / 明显不是 URL 的串要先挡在门外 —— 这个值会进 HTTP 请求，不校验就是 SSRF 面。
        if (hasBase) {
            const std::string nb = rta::meta::llm_normalize_base(f["base_url"]);
            if (nb.rfind("http://", 0) != 0 && nb.rfind("https://", 0) != 0)
                return "{\"ok\":false,\"error\":\"接口地址只支持 http:// 或 https://\"}";
        }

        rta::meta::LlmConfig c = rta::meta::llm_config_load(llm_conf_path());
        std::string changed;
        auto note = [&changed](const char* s) { if (!changed.empty()) changed += ","; changed += s; };
        if (clear)         { c.apiKey.clear(); note("key"); }
        else if (hasKey)   { c.apiKey = f["key"]; note("key"); }
        if (hasModel)      { c.model = f["model"]; note("model"); }
        if (hasBase)       { c.baseUrl = rta::meta::llm_base_url(f["base_url"]); note("baseUrl"); }
        if (hasCap) {
            std::string capStr = f.count("llmmonthlycap") ? f["llmmonthlycap"] : f["monthly_cap"];
            c.monthlyCap = atoi(capStr.c_str());
            note("monthlyCap");
        }
        // 1.1.4-beta4：联网检索端点。provider 用后端归一化结果（未知值回落 deepseek，绝不落非法值）。
        if (hasProv)       { c.searchProvider = rta::meta::ds_provider_norm(f["search_provider"]); note("searchProvider"); }
        if (hasSBase)      { c.searchBaseUrl = f["search_base_url"]; note("searchBaseUrl"); }
        if (sKeyClear)     { c.searchKey.clear(); note("searchKey"); }
        else if (hasSKey && !f["search_key"].empty()) { c.searchKey = f["search_key"]; note("searchKey"); }
        if (!rta::meta::llm_config_save_merge(c, llm_conf_path()))
            return "{\"ok\":false,\"error\":\"写入 rlplayer-llm.conf 失败（文件被占用？）\"}";
        // 日志只记「改了哪些字段 + 掩码」，绝不记值：launcher/playback 日志会进诊断包。
        play_log("LLM_CONF 更新 fields=" + changed +
                 " key=" + (c.apiKey.empty() ? std::string("(未设置)") : rta::meta::llm_mask_key(c.apiKey)) +
                 " model=" + c.model + " (proxy 行等既有内容保留)");
        std::string out = llm_status_json();
        if (!out.empty() && out.back() == '}') {
            out.pop_back();
            out += ",\"changed\":\"" + jesc(changed) + "\"}";
        }
        return out;
    }

    // ---------------- 20 段参数均衡 PEQ（261024-02 #6）----------------
    // GET  /api/peq            → 当前状态 + 预设列表 + 频响曲线
    // POST /api/peq            → 更新 bypass/preamp/bands（热更新 + 落盘），返回同样结构
    // POST /api/peq/preset     → action=save|load|delete|reset & name=...
    if (rq.path.rfind("/api/peq", 0) == 0) {
        ct = "application/json; charset=utf-8";
        if (!g_peq) peq_load_current();

        if (rq.path.rfind("/api/peq/preset", 0) == 0) {
            std::map<std::string, std::string> f;
            std::istringstream is(rq.body);
            std::string tok;
            while (std::getline(is, tok, '&')) {
                const size_t e = tok.find('=');
                if (e == std::string::npos) continue;
                f[urlDecode(tok.substr(0, e))] = urlDecode(tok.substr(e + 1));
            }
            const std::string action = f.count("action") ? f["action"] : "";
            const std::string name   = f.count("name") ? f["name"] : "";
            // 2026-11-17：原生 EQ 页用 action=list 拉预设名，旧实现一律「未知 action」拒绝，
            // 导致预设下拉永远为空。列表本就随 peq_state_json 下发，直接复用同一份状态。
            if (action == "list") return peq_state_json(false);
            if (action == "reset") {
                rta::dsp::PeqSettings s = rta::dsp::peq_flat_settings();
                g_peq->set_settings(s);
                peq_save_current(s);
                invalidate_prefetch_cache();
                return peq_state_json(true);
            }
            if (action == "save") {
                if (name.empty()) return "{\"ok\":false,\"error\":\"缺少预设名\"}";
                if (name.size() > 64) return "{\"ok\":false,\"error\":\"预设名太长（最多 64 字节）\"}";
                rta::dsp::PeqSettings s = g_peq->settings();
                s.presetName = name;
                std::map<std::string, rta::dsp::PeqSettings> user;
                peq_load_presets_file(user);
                user[name] = s;
                if (!peq_save_presets_file(user)) return "{\"ok\":false,\"error\":\"写预设文件失败\"}";
                g_peq->set_settings(s);
                peq_save_current(s);
                invalidate_prefetch_cache();
                return peq_state_json(true);
            }
            if (action == "load") {
                rta::dsp::PeqSettings s;
                bool ok = false;
                if (rta::dsp::peq_builtin_preset(name, s)) {
                    ok = true;
                } else {
                    std::map<std::string, rta::dsp::PeqSettings> user;
                    peq_load_presets_file(user);
                    auto it = user.find(name);
                    if (it != user.end()) { s = it->second; s.presetName = name; ok = true; }
                }
                if (!ok) return "{\"ok\":false,\"error\":\"没有这个预设\"}";
                g_peq->set_settings(s);
                peq_save_current(s);
                invalidate_prefetch_cache();
                return peq_state_json(true);
            }
            if (action == "delete") {
                std::map<std::string, rta::dsp::PeqSettings> user;
                peq_load_presets_file(user);
                if (user.erase(name) == 0) return "{\"ok\":false,\"error\":\"没有这个用户预设（内置预设不能删除）\"}";
                if (!peq_save_presets_file(user)) return "{\"ok\":false,\"error\":\"写预设文件失败\"}";
                return peq_state_json(true);
            }
            return "{\"ok\":false,\"error\":\"未知 action\"}";
        }

        if (rq.method == "POST") {
            std::map<std::string, std::string> f;
            std::istringstream is(rq.body);
            std::string tok;
            while (std::getline(is, tok, '&')) {
                const size_t e = tok.find('=');
                if (e == std::string::npos) continue;
                f[urlDecode(tok.substr(0, e))] = urlDecode(tok.substr(e + 1));
            }
            rta::dsp::PeqSettings s = g_peq->settings();
            if (f.count("bypass")) s.bypass = (f["bypass"] == "1" || f["bypass"] == "true");
            if (f.count("preamp")) s.preampDb = std::min(std::max(std::atof(f["preamp"].c_str()), -24.0), 24.0);
            if (f.count("name") && !f["name"].empty()) s.presetName = f["name"];
            if (f.count("bands")) {
                std::vector<rta::dsp::PeqBand> bands;
                if (!peq_parse_bands_param(f["bands"], bands))
                    return "{\"ok\":false,\"error\":\"bands 参数格式不对（应为 序号,类型,频率,增益,Q;...）\"}";
                s.bands = bands;
            }
            g_peq->set_settings(s);
            if (!peq_save_current(s)) return "{\"ok\":false,\"error\":\"写 rlplayer-peq.txt 失败\"}";
            invalidate_prefetch_cache();
            return peq_state_json(true);
        }
        return peq_state_json(true);
    }

    // ---------------- 耳机 EQ（OPRA 预设管理）----------------
    if (rq.path.rfind("/api/opra/index", 0) == 0) {
        ct = "application/json; charset=utf-8";
        rta::dsp::OpraService::instance().init(rta::platform::module_dir_utf8() + "/data/opra_index.json", rta::platform::module_dir_utf8());
        const auto& index = rta::dsp::OpraService::instance().index();
        // 261023-03 第6条：显式带 ?q= 但值为空 → 返回空列表。
        // 用户抱怨「什么都没输入就匹配到 100 个」：旧逻辑 q 为空时会走「全量索引」分支。
        // 注意保留「不带 q 参数 = 全量索引」的老语义：前端第一次搜索时靠它一次性拉
        // data/opra_index.json 做本地过滤（loadOpraIndex），不能一起改空。
        std::string q;
        bool hasQ = false;
        const size_t qpos = rq.path.find("?q=");
        if (qpos != std::string::npos) {
            hasQ = true;
            q = urlDecode(rq.path.substr(qpos + 3));
            const size_t amp = q.find('&');      // 允许 &limit=... 之类后续参数
            if (amp != std::string::npos) q = q.substr(0, amp);
        }
        // 空白查询（?q=%20 / ?q=+）也要按空处理：用户 #6 的判据是「什么都没输入就不能列出型号」，
        // 不能只在 protocol 层挡住空串（filter 内部才 trim，trim 后为空会回落成「全量前 100 条」）。
        if (hasQ) {
            size_t b = 0, e2 = q.size();
            while (b < e2 && (unsigned char)q[b] <= ' ') ++b;
            while (e2 > b && (unsigned char)q[e2 - 1] <= ' ') --e2;
            q = q.substr(b, e2 - b);
        }
        std::ostringstream j;
        if (hasQ && q.empty()) {
            j << "{\"ok\":true,\"count\":0,\"items\":[],\"q\":\"\",\"emptyQuery\":true}";
        } else if (hasQ) {
            auto items = index.filter(q, 100);
            j << "{\"ok\":true,\"count\":" << items.size() << ",\"items\":[";
            for (size_t i = 0; i < items.size(); ++i) {
                if (i) j << ",";
                j << "[\"" << jesc(items[i].id) << "\",\"" << jesc(items[i].vendor) << "\",\"" << jesc(items[i].name) << "\"]";
            }
            j << "]}";
        } else {
            // 不带 q：索引 bootstrap（全量给前端做本地过滤）
            j << "{\"ok\":true,\"count\":" << index.size() << ",\"items\":[";
            bool first = true;
            for (const auto& it : index.items()) {
                if (!first) j << ",";
                first = false;
                j << "[\"" << jesc(it.id) << "\",\"" << jesc(it.vendor) << "\",\"" << jesc(it.name) << "\"]";
            }
            j << "]}";
        }
        return j.str();
    }
    if (rq.path.rfind("/api/opra/presets", 0) == 0) {
        ct = "application/json; charset=utf-8";
        rta::dsp::OpraService::instance().init(rta::platform::module_dir_utf8() + "/data/opra_index.json", rta::platform::module_dir_utf8());
        std::string productId;
        bool forceRefresh = false;
        const size_t qpos = rq.path.find('?');
        if (qpos != std::string::npos) {
            std::istringstream qs(rq.path.substr(qpos + 1));
            std::string tok;
            while (std::getline(qs, tok, '&')) {
                const size_t eq = tok.find('=');
                if (eq == std::string::npos) continue;
                const std::string k = urlDecode(tok.substr(0, eq));
                const std::string v = urlDecode(tok.substr(eq + 1));
                if (k == "productId" || k == "id") productId = v;
                else if (k == "refresh") forceRefresh = (v == "1" || v == "true");
            }
        }
        if (productId.empty()) {
            return "{\"ok\":false,\"error\":\"缺少 productId 参数\"}";
        }
        std::vector<rta::dsp::OpraPreset> presets;
        bool fromCache = false;
        std::string err;
        bool ok = rta::dsp::OpraService::instance().get_presets(productId, presets, fromCache, err, forceRefresh);
        if (!ok && presets.empty()) {
            std::ostringstream j;
            j << "{\"ok\":false,\"error\":\"" << jesc(err.empty() ? "获取预设失败" : err) << "\"}";
            return j.str();
        }
        std::ostringstream j;
        j << "{\"ok\":true,\"fromCache\":" << (fromCache ? "true" : "false");
        if (!err.empty()) j << ",\"msg\":\"" << jesc(err) << "\"";
        j << ",\"items\":[";
        for (size_t i = 0; i < presets.size(); ++i) {
            const auto& p = presets[i];
            if (i) j << ",";
            j << "{\"id\":\"" << jesc(p.id) << "\""
              << ",\"author\":\"" << jesc(p.author) << "\""
              << ",\"details\":\"" << jesc(p.details) << "\""
              << ",\"link\":\"" << jesc(p.link) << "\""
              << ",\"gainDb\":" << p.gainDb
              << ",\"bandsCount\":" << p.bands.size()
              << "}";
        }
        j << "]}";
        return j.str();
    }
    if (rq.path.rfind("/api/opra/apply", 0) == 0) {
        ct = "application/json; charset=utf-8";
        rta::dsp::OpraService::instance().init(rta::platform::module_dir_utf8() + "/data/opra_index.json", rta::platform::module_dir_utf8());
        std::string productId, presetId;
        std::istringstream is(rq.body);
        std::string tok;
        while (std::getline(is, tok, '&')) {
            const size_t eq = tok.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = urlDecode(tok.substr(0, eq));
            const std::string v = urlDecode(tok.substr(eq + 1));
            if (k == "productId") productId = v;
            else if (k == "presetId") presetId = v;
        }
        if (productId.empty() || presetId.empty()) {
            return "{\"ok\":false,\"error\":\"缺少 productId 或 presetId 参数\"}";
        }
        std::string outRelPath, err;
        bool ok = rta::dsp::OpraService::instance().apply_preset(productId, presetId, path_in_exe_dir(""), outRelPath, err);
        if (!ok) {
            std::ostringstream j;
            j << "{\"ok\":false,\"error\":\"" << jesc(err) << "\"}";
            return j.str();
        }
        invalidate_prefetch_cache();
        std::ostringstream j;
        j << "{\"ok\":true,\"path\":\"" << jesc(outRelPath) << "\""
          << ",\"productId\":\"" << jesc(productId) << "\""
          << ",\"presetId\":\"" << jesc(presetId) << "\""
          // 2026-10-25（耳机 EQ 热重载时序）：这里**故意不写 g_params.eqFile**。
          // 前端 applyOpraPreset 紧接着一定会发 saveSettings(true) → POST /api/settings
          // （body 里带 eq=<这个 path>），热重载统一在那边按 "g_params.eqFile != clean" 触发。
          // 如果这里先把 g_params.eqFile 改成同样的值，那边就会判成"没变化" ⟹ 永不热重载。
          // 也正因如此，只有一处重启点：不会因为 apply + save 而重启两次（那会让用户听两遍卡顿）。
          << ",\"hotReload\":\"pending-settings\""
          << "}";
        return j.str();
    }

    // ---------------- U16（上游 v3.3.11）：工作台命名配置档 ----------------
    // GET  /api/profiles               列表：active + profiles[{id,name,keys,eqId?,createdAt}]
    // POST /api/profiles?save=<name>   把当前听感键快照成命名档（不含设备/独占/缓冲）
    // POST /api/profiles?apply=<id>    档内键合并写回 /api/settings；危险/不支持键 skip 并如实返回
    // POST /api/profiles?delete=<id>   删除；重复删除/未知档 → 404 + profiles.not_found
    if (rq.path.rfind("/api/profiles", 0) == 0) {
        ct = "application/json; charset=utf-8";
        return profile_request(rq.path, rq.method);
    }

    // 局域网监听状态（控制面默认只对本机开放）
    // ---------------- 播放设置持久化 ----------------
    // 没有这个，用户每次重启都要重新选滤波器/抖动/缓冲 —— 日常用起来很烦。
    if (rq.path.rfind("/api/settings", 0) == 0) {
        ct = "application/json; charset=utf-8";
        const std::string sp = path_in_exe_dir("rlplayer-settings.conf");
        if (rq.method == "POST" && !rq.body.empty()) {
            // 2026-10-23（真实事故后加固）：旧实现 std::ios::trunc + 只写本次提交的键 ——
            // 任何「只提交部分键」的客户端都会把其余设置整份清空。
            // 事故复现：测试脚本只 POST eq=… 一个键 → backend/volume 等被抹掉 → 重启后回落
            // wasapi + 0 dB → 直接对用户听音设备出声（违反铁律 1）。
            // 现在改为**合并写**：先读全量 kv，覆盖本次提交的白名单键，再整体写回。
            // 2026-11-16（评审 BLOCKER）：整段「读全量 → 合并 → 准入 → 原子写回」全程持同一把
            // **递归**互斥（/api/profiles?apply 会递归进这个 handler，非递归锁会自死锁）。
            // 副作用（扫描线程数 / 流式解码 / 族策略）**一律放到写盘成功之后** —— 旧实现边解析
            // 边生效，422 只挡住了磁盘，内存里已经是新值（下一个请求就按新值跑）。
            std::unique_lock<std::recursive_mutex> confLk(conf_mutex());
            const ConfSnapshot confSnap = conf_snapshot_locked();
            std::map<std::string, std::string> merged = confSnap.kv;
            std::vector<std::string> order = confSnap.order;
            if (confSnap.state != ConfFileState::Ok) {
                play_log(std::string("CONF_SNAPSHOT state=") +
                         (confSnap.state == ConfFileState::Missing ? "missing" : "empty") +
                         " keys=" + std::to_string(confSnap.kv.size()));
            }
            const std::string prevUiMode = merged.count("uimode") ? normalize_uimode_id(merged["uimode"]) : std::string("listen");
            ensure_mode_snapshot_initialized(merged, order, prevUiMode);
            std::string targetUiMode = prevUiMode;
            bool hasPendingUiMode = false;
            // 2026-10-25（耳机 EQ 热重载）：本次提交里 eq/ir/irgpu 是否真的变了。
            // 只在这里记「变没变」，写盘之后再统一决定要不要热重启（保证只重启一次）。
            bool eqChanged = false, irChanged = false, irgpuChanged = false;
            // 2026-11-16：本次提交要生效的内存副作用 —— 先只记值，写盘成功后再执行。
            int pendingScanThreads = -1;           // <0 = 本次没提交
            bool pendingStreamDecodeSet = false;   // 本次提交了 streamdecode
            bool pendingStreamDecode = true;
            bool hasPendingGpuVendor = false;
            std::string pendingGpuVendor;
            // U5：rateFamilyPolicy 值域 prefer|strict|compatible；uimode 值域 listen|pro；volume 严格数字校验。
            // 非法值直接拒绝，不静默回落也不写 conf。
            {
                std::istringstream vp(rq.body);
                std::string vt;
                while (std::getline(vp, vt, (char)38)) {
                    const size_t e = vt.find((char)61);
                    if (e == std::string::npos) continue;
                    const std::string vk = urlDecode(vt.substr(0, e));
                    const std::string vv = urlDecode(vt.substr(e + 1));
                    if (vk == "rateFamilyPolicy" && !rta::audio::valid_rate_family_policy(vv)) {
                        rta::net::webui_set_status(400);
                        return "{\"ok\":false,\"error\":\"rateFamilyPolicy 只接受 prefer / strict / compatible\"}";
                    }
                    if (vk == "ui_profile" && !vv.empty() &&
                        vv != "bitperfect" && vv != "pcm" && vv != "dsd" && vv != "pcm2dsd" && vv != "custom") {
                        rta::net::webui_set_status(400);
                        return "{\"ok\":false,\"error\":\"ui_profile 参数非法\"}";
                    }
                    if (vk == "uimode") {
                        if (vv != "listen" && vv != "pro") {
                            rta::net::webui_set_status(400);
                            return "{\"ok\":false,\"error\":\"uimode 只接受 listen / pro\"}";
                        }
                        targetUiMode = vv;
                        hasPendingUiMode = true;
                    }
                    if (vk == "volume") {
                        double db = 0.0;
                        if (!parse_num_strict(vv, db)) {
                            rta::net::webui_set_status(400);
                            return "{\"ok\":false,\"error\":\"volume 参数非法：必须是有限数字（范围 -120..+20 dB）\"}";
                        }
                    }
                }
            }
            const bool uiModeChanged = hasPendingUiMode && (targetUiMode != prevUiMode);
            if (uiModeChanged) {
                switch_mode_conf_state(merged, order, prevUiMode, targetUiMode);
            }
            const std::string activeUiMode = targetUiMode;
            const auto preSnapStr = [&](const char* kk) -> std::string {
                auto it = merged.find(kk);
                return it == merged.end() ? std::string() : it->second;
            };
            const std::string prePostBackend = normalize_backend_id(preSnapStr("backend"));
            const std::string prePostBackendEff = prePostBackend.empty() ? std::string("coreaudio") : prePostBackend;
            const std::string prePostUpnpDev = preSnapStr("upnpdev");
            const std::string prePostDevice  = preSnapStr("device");
            const std::string prePostRate    = preSnapStr("rate");
            const auto prePostDsdParsed      = parse_dsd_setting(preSnapStr("dsd"));
            const std::string prePostDsdNorm = std::to_string(prePostDsdParsed.level >= 0 ? prePostDsdParsed.level : 0);
            const std::string prePostDirSdm  = (preSnapStr("directsdm") == "1" || preSnapStr("directsdm") == "true") ? "1" : "0";
            const std::string prePostShaper  = preSnapStr("shaper");
            bool rateExplicitlyPosted = false;
            std::string postedRateValue;
            bool dsdExplicitlyPosted = false;
            std::string postedDsdNorm;
            bool directSdmExplicitlyPosted = false;
            std::string postedDirectSdmNorm;
            bool shaperExplicitlyPosted = false;
            std::string postedShaperValue;
            bool uiProfileExplicitlyPosted = false;
            std::istringstream is(rq.body);
            std::string tok;
            while (std::getline(is, tok, (char)38)) {
                const size_t e = tok.find((char)61);
                if (e == std::string::npos) continue;
                const std::string k = urlDecode(tok.substr(0, e));
                const std::string v = urlDecode(tok.substr(e + 1));
                if (k.empty() || v.size() > 512) continue;
                bool okKey = false;
                for (const char* allow : { "ui_profile", "rate", "rateFamilyPolicy", "filter", "filterNx", "shaper", "dsd", "modorder",
                                           // 2026-11-11（1.1.7.1）：严格独占（Hog Mode）开关。
                                           // 旧白名单漏了这一个键 ⟹ POST /api/settings hogexcl=1 被
                                           // **静默丢弃**（实测：/api/settings 回 ok:true merged:true
                                           // 但 conf 里没有该键、/api/settings 读回也没有）。
                                           // web 版设置页的 sp_hogexcl 勾选因此从不落盘，重启后
                                           // 回落到 PlayParams 默认值 true —— 勾选状态与真实行为脱节。
                                           "hogexcl",
                                           "buffer", "volume", "loudness", "isp", "twostage",
                                           "device", "bits", "taps", "atten", "transition", "phase",
                                           "modfamily", "oobgain", "ahmbits", "modcut", "moddith", "ir", "irgpu", "ramp", "theme", "uistyle", "uimode", "lang", "remoteview", "eq",
                                           "gpuvendor", "dsdnative", "directsdm", "dsdkind", "dsdconv", "dsd2stage",
                                           "backend", "naahost", "upnpdev", "channels", "trim",
                                           "inbackend", "indev", "inoffset", "inbuf", "inmon",
                                           "inseconds", "inout",
                                           "sdmfilt", "sdmfiltnx", "streamdecode",
                                           // 大文件流式播放（2026-10-25）：阈值与峰值预扫窗口
                                           "stream_threshold_mb", "isp_prescan_sec",
                                           // 耳机 EQ (OPRA)
                                           "opraproduct", "oprapreset", "opravendor",
                                           // 元数据补全(P1.5):总开关与 LLM 固定两键;
                                           // 源开关 metasrc_<id> 按注册表动态放行(见下);
                                           // P3④b AI 综合开关 metasummary (默认0)
                                           "metaon", "metallm", "metasummary", "metaaifill", "metasrcorder", "llmmonthlycap", "scanthreads", "scanThreads",
                                           "cast_upsample", "cast_upsample_ceiling", "cast_upsample_force",
                                           "updbeta",
                                           // 1.1.4 单曲页分析：默认关闭的"播放即后台分析"
                                           "autoanl",
                                           // ReplayGain / Album Gain
                                           "rg.mode", "rg_mode", "rgmode", "rg",
                                           "rg.preventClipping", "rg.preventclipping", "rg_preventclipping", "rgpreventclip",
                                           "rg.preamp", "rg_preamp", "rgpreamp", "preamp" })
                    if (k == allow) okKey = true;
                if (!okKey && k.rfind("metasrc_", 0) == 0) {
                    const std::string id = k.substr(8);
                    for (const rta::meta::ProviderDesc& pd : rta::meta::provider_registry())
                        if (id == pd.id) { okKey = true; break; }
                }
                if (!okKey) continue;
                std::string clean;
                for (char ch : v) if (ch != 10 && ch != 13) clean += ch;
                // 2026-11-07（1.1.4-beta3）：数据源顺序键只认注册表 id。落盘前统一规范化
                //（去未知 id / 去重 / 把没提到的 id 按默认顺序补到尾部），conf 里永远是一个完整排列，
                // 读侧不必再做第二套猜测。空值 = 回到默认顺序（显式写全，便于人工核对）。
                if (k == "volume") {
                    double db = 0.0;
                    if (parse_num_strict(clean, db)) {
                        db = std::clamp(db, -120.0, 20.0);
                        char nb[32];
                        std::snprintf(nb, sizeof(nb), "%g", db);
                        clean = nb;
                    }
                }
                if (k == "metasrcorder")
                    clean = rta::meta::pv_order_join(rta::meta::pv_parse_order(clean));
                // 2026-11-16：这里以前当场 Library::setScanThreads / set_stream_decode_enabled。
                // 那是「闸门之前已生效」的真 BUG：422 只挡住了磁盘。现在统一改为**只记值**，
                // 等到 conf 原子写盘成功之后才真正生效（见下方「副作用统一放在写盘成功之后」）。
                if (k == "scanThreads" || k == "scanthreads") {
                    const int st = atoi(clean.c_str());
                    if (st > 0) pendingScanThreads = st;
                }
                if (k == "streamdecode") {
                    pendingStreamDecodeSet = true;
                    pendingStreamDecode = (clean != "0" && clean != "false");
                }
                // ---- 2026-10-25（耳机 EQ "切了没变化" · 根因 1）：同步内存里的 g_params ----
                // 旧实现只把键值写进 conf，g_params 完全不动 —— 于是"设置页选了 EQ"这件事
                // 对正在播的这一首、对下一次 /api/skip，都是不存在的（g_params 里还是旧值/空值）。
                // 这里只记"变了没变"，真正的热重载放到写完 conf 之后统一做（只重启一次）。
                if (k == "eq") {
                    const PlayParams cur = params_snapshot();
                    if (cur.eqFile != clean) eqChanged = true;
                } else if (k == "ir") {
                    const PlayParams cur = params_snapshot();
                    if (cur.convIr != clean) irChanged = true;
                } else if (k == "irgpu") {
                    const PlayParams cur = params_snapshot();
                    const bool g = (clean == "1");
                    if (cur.convGpu != g) irgpuChanged = true;
                } else if (k == "gpuvendor") {
                    clean = rta::dsp::normalize_gpu_vendor(clean);
                    hasPendingGpuVendor = true;
                    pendingGpuVendor = clean;
                }
                if (k == "rate") {
                    rateExplicitlyPosted = true;
                    postedRateValue = clean;
                } else if (k == "dsd") {
                    dsdExplicitlyPosted = true;
                    const auto dp = parse_dsd_setting(clean);
                    postedDsdNorm = (dp.level >= 0) ? std::to_string(dp.level) : clean;
                } else if (k == "directsdm") {
                    directSdmExplicitlyPosted = true;
                    postedDirectSdmNorm = (clean == "1" || clean == "true") ? "1" : "0";
                } else if (k == "shaper") {
                    shaperExplicitlyPosted = true;
                    postedShaperValue = clean;
                } else if (k == "ui_profile") {
                    uiProfileExplicitlyPosted = true;
                }
                conf_set_ordered(merged, order, k, clean);
                if (is_mode_scoped_setting_key(k)) {
                    conf_set_ordered(merged, order, mode_scoped_conf_key(activeUiMode, k), clean);
                }
            }
            // ---- U12（2026-11-16）：1-bit SDM 拐点准入 —— 保存前置闸门（白名单合并后、写盘前）----
            // 为什么卡在写盘前：设置页把拐点写进 conf 只要一次 POST；等开流再拒绝时用户已经
            // "保存成功"，下次播放才炸。写盘前拒绝才叫"改不了 = 不会错"。
            // 只看**未来状态**（merged）：本次提交没带的键继承 conf 里的旧值。
            // 只在 dsd > 0（真出 DSD）且 1-bit（levels == 2，即非 AHM）时判：
            // PCM 输出与 AHM 多电平都不经过 1-bit corner 准入。
            {
                auto mergedStr = [&](const char* kk) -> std::string {
                    auto it = merged.find(kk);
                    return it == merged.end() ? std::string() : it->second;
                };
                const auto dsd = parse_dsd_setting(mergedStr("dsd"));
                if (dsd.level < 0) {
                    rta::net::webui_set_status(400);
                    return "{\"ok\":false,\"code\":\"dsd.invalid\",\"error\":\"DSD 倍率只支持 0 / 64 / 128 / 256 / 512\"}";
                }
                if (dsd.native || (dsd.level > 0 && mergedStr("dsdnative") == "1")) {
                    rta::net::webui_set_status(422);
                    return "{\"ok\":false,\"code\":\"dsd.native_unavailable\",\"error\":\"macOS 不支持 Native DSD，请选择 DoP\"}";
                }
                if (merged.count("dsd")) {
                    const std::string dsdNorm = std::to_string(dsd.level);
                    conf_set_ordered(merged, order, "dsd", dsdNorm);
                    conf_set_ordered(merged, order, mode_scoped_conf_key(activeUiMode, "dsd"), dsdNorm);
                }
                if (dsd.dop) {
                    conf_set_ordered(merged, order, "dsdnative", "0");
                    conf_set_ordered(merged, order, mode_scoped_conf_key(activeUiMode, "dsdnative"), "0");
                }
                const int futureDsd = dsd.level;
                const std::string famText = mergedStr("modfamily");
                if (futureDsd > 0 && sdm_gate_applies_to_family(famText)) {
                    const double cutKhz = std::atof(mergedStr("modcut").c_str());
                    const rta::dsp::SdmCornerAdmission adm = sdm_gate_admission(famText, cutKhz);
                    if (!adm.admitted) {
                        play_log(std::string("SETTINGS_REJECT sdm_corner code=") + adm.code +
                                 " family=" + (famText.empty() ? std::string("dsd") : famText) +
                                 " modcut=" + std::to_string(cutKhz) +
                                 " dsd=" + std::to_string(futureDsd));
                        rta::net::webui_set_status(422);
                        std::ostringstream ej;
                        ej << "{\"ok\":false,\"code\":\"" << jesc(adm.code)
                           << "\",\"error\":\"" << jesc(sdm_gate_human(adm)) << "\"}";
                        return ej.str();
                    }
                }
            }
            // ---- 输出后端 / 设备切换时，PCM/DSD 升频采样率与 bit 率自动适配新设备能力 ----
            {
                auto mergedStr2 = [&](const char* kk) -> std::string {
                    auto it = merged.find(kk);
                    return it == merged.end() ? std::string() : it->second;
                };
                auto setScoped = [&](const std::string& kk, const std::string& vv) {
                    conf_set_ordered(merged, order, kk, vv);
                    if (is_mode_scoped_setting_key(kk)) {
                        conf_set_ordered(merged, order, mode_scoped_conf_key(activeUiMode, kk), vv);
                    }
                };
                const std::string nextBackend = normalize_backend_id(mergedStr2("backend"));
                const std::string nextBackendEff = nextBackend.empty() ? std::string("coreaudio") : nextBackend;
                const std::string nextUpnpDev = mergedStr2("upnpdev");
                const std::string nextDevice  = mergedStr2("device");
                const bool endpointChanged =
                    (nextBackendEff != prePostBackendEff) ||
                    (nextBackendEff == "upnp" && nextUpnpDev != prePostUpnpDev) ||
                    ((nextBackendEff == "coreaudio" || nextBackendEff == "coreaudio-shared") && nextDevice != prePostDevice);

                const bool rateModified = rateExplicitlyPosted && (postedRateValue != prePostRate);
                const bool dsdModified  = dsdExplicitlyPosted && (postedDsdNorm != prePostDsdNorm);
                const bool dirModified  = directSdmExplicitlyPosted && (postedDirectSdmNorm != prePostDirSdm);

                if (!uiProfileExplicitlyPosted && (rateModified || dsdModified || dirModified)) {
                    if (!mergedStr2("ui_profile").empty()) {
                        setScoped("ui_profile", "");
                    }
                }

                const bool rateUnchangedByPost   = !rateModified;
                const bool dsdUnchangedByPost    = !dsdModified;
                const bool dirSdmUnchangedByPost = !dirModified;
                const bool shaperCanAdapt        = !shaperExplicitlyPosted || (postedShaperValue == prePostShaper);

                if (endpointChanged && rateUnchangedByPost && dsdUnchangedByPost && dirSdmUnchangedByPost) {
                    const std::string curProfile = mergedStr2("ui_profile");
                    const std::string curRate    = mergedStr2("rate");
                    const auto curDsd            = parse_dsd_setting(mergedStr2("dsd"));
                    const std::string curDirSdm  = mergedStr2("directsdm");
                    const bool isDirectSdm       = (curDirSdm == "1" || curDirSdm == "true");
                    const std::string curShaper  = mergedStr2("shaper");

                    enum class AutoIntent { None, Pcm, Dsd };
                    AutoIntent intent = AutoIntent::None;
                    if (curProfile == "dsd" || curProfile == "pcm2dsd") {
                        intent = AutoIntent::Dsd;
                    } else if (curProfile == "pcm") {
                        intent = AutoIntent::Pcm;
                    } else if (curProfile == "bitperfect") {
                        intent = AutoIntent::None;
                    } else if (!isDirectSdm && curDsd.level > 0) {
                        intent = AutoIntent::Dsd;
                    } else if (!isDirectSdm && curDsd.level == 0 && !is_src_or_follow_rate(curRate) && curRate != "max") {
                        intent = AutoIntent::Pcm;
                    }

                    if (intent != AutoIntent::None && nextBackendEff != "null" && nextBackendEff != "naa") {
                        int bits = std::atoi(mergedStr2("bits").c_str());
                        if (bits <= 0) bits = 24;
                        int ch = std::atoi(mergedStr2("channels").c_str());
                        if (ch <= 0) ch = 2;

                        auto ensureIntentProfile = [&]() {
                            if (curProfile.empty() || curProfile == "custom") {
                                setScoped("ui_profile", intent == AutoIntent::Dsd ? "dsd" : "pcm");
                            }
                        };

                        auto applyDegradeSrc = [&](const std::string& why) {
                            ensureIntentProfile();
                            if (curDsd.level > 0 || !is_src_or_follow_rate(curRate) || isDirectSdm) {
                                play_log("DEVICE_CAP_ADAPT " + why + " -> dsd=0 rate=src");
                            }
                            setScoped("dsd", "0");
                            setScoped("dsdnative", "0");
                            setScoped("directsdm", "0");
                            setScoped("rate", "src");
                            if (shaperCanAdapt && !curShaper.empty() && curShaper != "none") {
                                setScoped("shaper", "none");
                            }
                        };

                        auto applyExclusiveCaps = [&](const std::string& label,
                                                      const std::vector<uint32_t>& rates,
                                                      bool hasDop,
                                                      const std::string& dopMaxStr,
                                                      uint32_t pcmCap) {
                            if (rates.empty()) return;
                            ensureIntentProfile();
                            int dopLvl = hasDop ? rta::engine::dsd_level_from_name(dopMaxStr) : 0;
                            if (dopLvl > rta::engine::kPresetDsdMaxLevel) dopLvl = rta::engine::kPresetDsdMaxLevel;
                            if (intent == AutoIntent::Dsd && dopLvl > 0) {
                                const std::string newDsd = std::to_string(dopLvl);
                                if (newDsd != std::to_string(curDsd.level) || !is_src_or_follow_rate(curRate)) {
                                    play_log("DEVICE_CAP_ADAPT " + label + " intent=dsd from_dsd=" +
                                             std::to_string(curDsd.level) + " to_dsd=" + newDsd);
                                }
                                setScoped("dsd", newDsd);
                                setScoped("dsdnative", "0");
                                setScoped("rate", "src");
                                if (shaperCanAdapt) setScoped("shaper", "none");
                                const std::string fam = mergedStr2("modfamily");
                                const double cutKhz = std::atof(mergedStr2("modcut").c_str());
                                const bool bad1Bit = fam.empty() || fam == "ahm" ||
                                    (sdm_gate_applies_to_family(fam) && !sdm_gate_admission(fam, cutKhz).admitted);
                                if (bad1Bit) {
                                    setScoped("modfamily", "ec");
                                    setScoped("modorder", "7");
                                    setScoped("modcut", "0");
                                }
                            } else {
                                const uint32_t targetRate = rta::engine::preset_max_pcm_rate(rates, pcmCap);
                                setScoped("dsd", "0");
                                setScoped("dsdnative", "0");
                                setScoped("directsdm", "0");
                                if (targetRate > 0) {
                                    const std::string newRateStr = std::to_string(targetRate);
                                    if (newRateStr != curRate || curDsd.level > 0) {
                                        play_log("DEVICE_CAP_ADAPT " + label + " -> dsd=0 rate=" + newRateStr +
                                                 " (was dsd=" + std::to_string(curDsd.level) + " rate=" + curRate + ")");
                                    }
                                    setScoped("rate", newRateStr);
                                    if (shaperCanAdapt && (curShaper.empty() || curShaper == "none")) {
                                        setScoped("shaper", "auto");
                                    }
                                } else {
                                    setScoped("rate", "src");
                                    if (shaperCanAdapt) setScoped("shaper", "none");
                                }
                            }
                        };

                        if (nextBackendEff == "coreaudio-shared") {
                            applyDegradeSrc("backend=coreaudio-shared");
                        } else if (nextBackendEff == "upnp") {
                            if (!nextUpnpDev.empty()) {
                                if (rta::net::CastManager::is_airplay_dev(nextUpnpDev)) {
                                    applyDegradeSrc("upnp-airplay=" + nextUpnpDev);
                                } else {
                                    rta::engine::DeviceCaps upnpCaps;
                                    probe_upnp_renderer_caps(nextUpnpDev, bits, upnpCaps);
                                    if (!upnpCaps.rates.empty()) {
                                        uint32_t capLimit = rta::engine::kPresetRateCap;
                                        const uint32_t ceilRate = parse_cast_upsample_ceiling_str(mergedStr2("cast_upsample_ceiling"));
                                        if (ceilRate > 0 && ceilRate < capLimit) capLimit = ceilRate;
                                        applyExclusiveCaps("upnp=" + nextUpnpDev,
                                                           upnpCaps.rates,
                                                           upnpCaps.dop,
                                                           upnpCaps.dopMax,
                                                           capLimit);
                                    }
                                }
                            }
                        } else if (nextBackendEff == "coreaudio") {
                            std::string caName;
                            bool devAirPlay = false;
                            bool devSharedOnly = false;
                            probe_coreaudio_device_meta(nextDevice, caName, devAirPlay, devSharedOnly);
                            if (devAirPlay || devSharedOnly) {
                                applyDegradeSrc(std::string("coreaudio-") + (devAirPlay ? "airplay" : "sharedOnly") +
                                                "=" + (nextDevice.empty() ? std::string("default") : nextDevice));
                            } else {
                                const auto caRates = probe_exclusive_rates(nextDevice, bits, ch);
                                if (!caRates.empty()) {
                                    const std::string dopMax = rta::engine::preset_dop_max_from_rates(caRates);
                                    applyExclusiveCaps("coreaudio=" + (nextDevice.empty() ? std::string("default") : nextDevice),
                                                       caRates,
                                                       !dopMax.empty(),
                                                       dopMax,
                                                       rta::engine::kPresetRateCap);
                                }
                            }
                        }
                    }
                }
            }
            // 原子替换（tmp + flush + close + rename；顺序保持首次出现次序，便于人工排查）。
            // 读者（load_conf_map/conf_get/settings_conf_value）持同一把锁，且文件只在 rename 时
            // 一步换掉 ⟹ 不存在「读到半截 conf」的窗口。
            std::string confWriteErr;
            if (!conf_write_all_locked(sp, order, merged, confWriteErr)) {
                play_log("CONF_WRITE_FAIL " + confWriteErr);
                return "{\"ok\":false,\"error\":\"" + jesc(confWriteErr.empty() ? std::string("写入失败") : confWriteErr) + "\"}";
            }
            confLk.unlock();   // 磁盘已落定：下面的副作用/热重载不再需要这把锁
            // ---- 2026-11-16：副作用统一放在写盘成功之后（旧实现边解析边生效，422 只挡了磁盘）----
            if (pendingScanThreads > 0)
                Library::instance().setScanThreads((size_t)pendingScanThreads);
            if (pendingStreamDecodeSet)
                rta::audio::set_stream_decode_enabled(pendingStreamDecode);
            if (hasPendingGpuVendor) {
                rta::dsp::set_gpu_vendor(pendingGpuVendor);
                rta::dsp::GpuBridge::instance().reload();
            }
            if (uiModeChanged) {
                switch_peq_for_mode(prevUiMode, activeUiMode);
            }
            params_store(build_params_from_conf_snapshot(params_snapshot()));
            invalidate_prefetch_cache();

            // ---- 2026-10-25（耳机 EQ "切了没变化" · 根因 1+2）：同步 g_params + 播放中热重载 ----
            // 顺序很重要：先把新值落进 g_params（跳曲/预解码/下次起播立刻用新的），
            // 再判断要不要为"正在播的这一首"重启管线。两件事都只在真的变了时做。
            const bool anyChange = !uiModeChanged && (eqChanged || irChanged || irgpuChanged);
            bool hotReloaded = false;
            if (anyChange) {
                // 只在「真的要重建管线」时热重载（g_params 已由全量快照刷新）：
                //   * 路径可读（或为空 = 明确不要 EQ）—— 用户还在手打路径时不要每字符重启；
                //   * 新 EQ/IR 与"本次播放实际用的那一个"确实不同。
                // 后者防止"用户反复保存同一个预设"把播放反复重启。
                PlayParams active = params_snapshot();
                const bool eqOk = eq_path_usable(active.eqFile);
                const bool irOk = eq_path_usable(active.convIr);
                if (eqOk && irOk) {
                    // 播放进度：用 played/total 的比例（两者都是输出帧，口径一致）
                    const size_t plNow = ps.played.load(), ttNow = ps.total.load();
                    const double frac = (ttNow > 0 && plNow < ttNow)
                                        ? (double)plNow / (double)ttNow : 0.0;
                    hotReloaded = eq_hot_reload(active, frac,
                                                eqChanged ? "eq-changed" : "ir-changed");
                }
            }
            {
                std::ostringstream j;
                j << "{\"ok\":true,\"merged\":true";
                if (uiModeChanged) j << ",\"uiModeChanged\":true";
                if (anyChange) j << ",\"eqChanged\":" << (eqChanged ? "true" : "false")
                                 << ",\"irChanged\":" << (irChanged ? "true" : "false");
                if (hotReloaded) j << ",\"hotReload\":true";
                j << ",\"kv\":{";
                bool firstK = true;
                for (const auto& kk : order) {
                    if (is_internal_mode_conf_key(kk)) continue;
                    const auto itv = merged.find(kk);
                    if (itv == merged.end()) continue;
                    if (!firstK) j << ",";
                    firstK = false;
                    j << "\"" << jesc(kk) << "\":\"" << jesc(itv->second) << "\"";
                }
                j << "}}";
                return j.str();
            }
        }
        // 2026-11-16：走持锁读取（写盘窗口里不会读到半截 conf；文件读不到时退 last-good）。
        const auto confNow = load_conf_map();
        std::ostringstream j;
        j << "{\"ok\":true,\"kv\":{";
        bool first = true;
        std::set<std::string> seen;                 // 元数据键缺省带出(缺省全开),见下
        std::map<std::string, std::string> kvs;     // 全量 k→v(旧键迁移带值用)
        for (const auto& kv : confNow) {
            const std::string& k = kv.first;
            if (is_internal_mode_conf_key(k)) continue;
            seen.insert(k);
            kvs[k] = kv.second;
            if (!first) j << ",";
            first = false;
            j << "\"" << jesc(k) << "\":\"" << jesc(kv.second) << "\"";
        }
        // 元数据开关缺省值(P1.5):没写进 conf 也要让 UI 拿到「开」。源开关输出新键
        // metasrc_<id>:新键未写而旧键(metaqq 等)存在 → 迁移带出旧值;都没有 → "1"。
        // 只读迁移 —— 写侧(POST 白名单)只认新键,下次保存后旧键自然消失。
        auto injectKv = [&](const std::string& k, const std::string& v) {
            if (seen.count(k) != 0) return;
            if (!first) j << ",";
            first = false;
            j << "\"" << jesc(k) << "\":\"" << jesc(v) << "\"";
        };
        injectKv("metaon", "1");
        injectKv("metallm", "1");
        injectKv("metasummary", "0");
        injectKv("metaaifill", "0");
        injectKv("llmmonthlycap", "0");
        injectKv("streamdecode", "1");
        injectKv("stream_threshold_mb", "200");
        injectKv("isp_prescan_sec", "20");
        injectKv("rg.mode", "off");
        // U5：采样率族策略缺省值（与 PlayParams 默认一致 = compatible）。
        // 没写进 conf 也要让设置页拿到当前档位，否则新装用户的设置页永远显示空档。
        injectKv("rateFamilyPolicy", "compatible");
        injectKv("uimode", "listen");
        injectKv("rg.preventClipping", "1");
        injectKv("rg.preamp", "0.0");
        for (const rta::meta::ProviderDesc& pd : rta::meta::provider_registry()) {
            const std::string nk = std::string("metasrc_") + pd.id;
            if (seen.count(nk) != 0) continue;
            const auto it = kvs.find("meta" + std::string(pd.id));   // metaqq/metanetease/metaitunes/metalrclib
            injectKv(nk, it == kvs.end() ? std::string("1") : it->second);
        }
        // ---------------- U12（2026-11-16）：顶层 additive 的 sdm 快照 ----------------
        // 只增不改：kv 结构与读侧一行不动。原生设置页的提示文案完全由 sdm.note 驱动
        //（前端不写死 100000 Hz —— 阈值/出路的真相源是 sdm_output_policy.h + 这里）。
        j << "},\"sdm\":" << sdm_status_json(kvs) << "}";
        return j.str();
    }

    // 输出设备列表（设置页里可以选，不再写死"默认设备"）
    if (rq.path.rfind("/api/devices", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::ostringstream j;
        j << "{\"ok\":true,\"devices\":[";
        bool first = true;
        for (const auto& d : mac_enum_devices()) {
            if (!d.hasOutput) continue;   // 只列输出设备（与 Windows 端点语义一致）
            if (!first) j << ",";
            first = false;
            // #8（ROADMAP-1.1.x 待办 8「DoP 载波只写不读」）：能力字段以前只写不读 ——
            // 本接口只给 mixRate/mixBits，UI 拿不到「这台设备支持哪些采样率、DoP 载波是哪个」。
            // 这里补两个字段，取值全部来自 **只读** caps（CoreAudio AudioObjectGetPropertyData，
            // 不开流、不抢 Hog、不改设备物理格式；同一个函数就是 /api/rates 与预设探测用的那个）：
            //   rates          = 设备报出的采样率表（升序；空 = 查询失败/端点不可用，不臆造）
            //   dopCarrierRate = 按 rates 推导出的最高 DoP 载波（Hz；0 = 没有可用载波）
            // 纪律：算不出载波就必须是 0。只报 44100/48000 的端点没有任何 DSD 载波，
            // 报 176400 就是谎称支持 DSD64/DSD128 —— 推导与 preset_dop_max_from_rates 同源，
            // 跨模型一致性由 tests/test_coreaudio.cpp 的 [1b] 段钉住。
            auto out = rta::platform::create_audio_output();
            const rta::platform::DeviceCaps dc = out ? out->caps(d.id) : rta::platform::DeviceCaps{};
            j << "{\"id\":\"" << jesc(d.id) << "\",\"name\":\"" << jesc(d.name) << "\""
              << ",\"default\":" << (d.isDefault ? "true" : "false")
              << ",\"channels\":" << d.channels
              << ",\"mixRate\":" << d.nominalRate
              << ",\"mixBits\":" << d.mixBits
              << ",\"mixFmt\":\"" << jesc(d.mixFmt) << "\""
              << ",\"rates\":[";
            for (size_t i = 0; i < dc.rates.size(); ++i) { if (i) j << ","; j << dc.rates[i]; }
            j << "],\"dopCarrierRate\":" << dc.dopCarrierRate
              // ---- 1.1.2 AirPlay 输出适配（AP-1.1/1.2/1.3/1.4）：传输类型与可读延迟 ----
              // 纪律（用户 2026-10-31 路线图）：① 按 CoreAudio transport 判类型，**不按设备名**；
              // ② 延迟只能来自系统属性并注明来源，**绝不写死 2 秒**；读不到就 latencyKnown=false；
              // ③ AirPlay 的端到端 bit-perfect 未获验证 ⟹ bitPerfectCapable 恒 false；
              // ④ DoP/Native 能力在 AirPlay 上已被平台层清零，这里只如实转发。
              << ",\"transportType\":" << dc.transportType
              << ",\"transport\":\"" << jesc(dc.transport) << "\""
              << ",\"sharedOnly\":" << (dc.sharedOnly ? "true" : "false")
              << ",\"latencyKnown\":" << (dc.latencyKnown ? "true" : "false")
              << ",\"latencyMs\":" << dc.latencyMs
              << ",\"latencySource\":\"" << jesc(dc.latencySource) << "\""
              << ",\"currentRate\":" << dc.currentRate
              << ",\"currentChannels\":" << dc.currentChannels
              << ",\"currentBufferFrames\":" << dc.currentBufferFrames
              << ",\"bitPerfectCapable\":" << (dc.bitPerfectCapable ? "true" : "false")
              << ",\"supportsHog\":" << (dc.exclusiveMode ? "true" : "false")
              << ",\"dsd\":\"" << (dc.dsd == rta::platform::DsdTransport::DoP ? "dop"
                                       : (dc.dsd == rta::platform::DsdTransport::Native ? "native" : "none")) << "\""
              << "}";
        }
        j << "]}";
        return j.str();
    }

    // 独占缓冲学习缓存重置（C1，2026-10-24 N300 欠载；方案 §5.3）。
    // 删除 <exe>\rlplayer-buffer-learned.json：之后每次播放都重新按用户设置尝试（必要时再学）。
    // 为什么需要它：学习缓存是为了「不每次都先失败一次」，但用户换了线/固件/驱动后，
    // 旧的 20ms 学习值可能不再必要 —— 不提供重置就只能靠改设置绕。
    if (rq.path.rfind("/api/buffer/reset", 0) == 0) {
        ct = "application/json; charset=utf-8";
        return "{\"ok\":true,\"note\":\"macOS 无 WASAPI 独占缓冲学习缓存（CoreAudio 由设备自管周期）\"}";
    }

#ifdef RL_FILTER_DETAIL_BUILT
    if (rq.method == "GET" && rq.path.rfind("/api/filter/detail?", 0) == 0) {
        ct = "application/json; charset=utf-8";
        const auto name = query_value(rq.path, "name");
        for (const auto& reference : kFilterDetails) {
            if (reference.name == name) return std::string(reference.json);
        }
        rta::net::webui_set_status(404);
        return "{\"ok\":false,\"error\":\"filter_detail_not_found\"}";
    }
#endif

    // 滤波器预设表（含每个预设【自带的相位】）：
    // 用户 2026-10-22 功能2 的诉求是「'跟随预设'到底跟的是什么」说不清。
    // 让后端把真相源交出来，前端只负责显示 —— 避免前端再抄一份相位表（那必然漂移）。
    if (rq.path.rfind("/api/filters", 0) == 0) {
        ct = "application/json; charset=utf-8";
        auto qget = [&](const char* key) -> double {
            std::string k = std::string("?") + key + "=";
            size_t q = rq.path.find(k);
            if (q == std::string::npos) {
                k = std::string("&") + key + "=";
                q = rq.path.find(k);
            }
            if (q == std::string::npos) return -1.0;
            return std::atof(rq.path.c_str() + q + k.size());
        };
        double contentHz = 20000.0;
        { const double v = qget("content"); if (v > 1000.0 && v < 200000.0) contentHz = v; }
        double srcFs = 44100.0;
        { const double v = qget("fs"); if (v >= 8000.0 && v <= 1536000.0) srcFs = v; }
        (void)contentHz;
        auto emit_item = [&](std::ostringstream& j, const rta::dsp::FilterPreset& fp,
                             const char* overrideName, const char* resolvedName) {
            const char* ph = (fp.phase == rta::dsp::PhaseKind::Minimum) ? "minimum"
                           : (fp.phase == rta::dsp::PhaseKind::Intermediate) ? "intermediate"
                           : "linear";
            const char* phCn = (fp.phase == rta::dsp::PhaseKind::Minimum) ? "最小相位"
                             : (fp.phase == rta::dsp::PhaseKind::Intermediate) ? "混合相位"
                             : "线性相位";
            const rta::dsp::FilterFamily fam = rta::dsp::filter_family(fp.name);
            j << "{\"name\":\"" << jesc(overrideName ? overrideName : fp.name) << "\""
              << ",\"phase\":\"" << ph << "\""
              << ",\"phaseName\":\"" << phCn << "\""
              << ",\"taps\":" << fp.taps
              << ",\"nominalTaps\":" << fp.taps
              << ",\"twoStage\":" << (fp.twoStage ? "true" : "false")
              << ",\"forNx\":" << (fp.forNx ? "true" : "false")
              << ",\"attenDb\":" << fp.attenDb
              << ",\"transition\":" << fp.transition
              << ",\"apodizing\":" << (fp.apodizing ? "true" : "false")
              << ",\"tapsPerInput\":" << fp.tapsPerInput
              << ",\"tapsSemantic\":\"" << (fp.tapsPerInput > 0 ? "perInput" : (fp.twoStage ? "twoStageNominal" : "nominalBudget")) << "\""
              << ",\"family\":\"" << jesc(rta::dsp::filter_family_id(fam)) << "\""
              << ",\"familyLabel\":\"" << jesc(rta::dsp::filter_family_full_label(fp.name)) << "\"";
            if (resolvedName && *resolvedName) {
                j << ",\"resolved\":\"" << jesc(resolvedName) << "\"";
            }
            j << "}";
        };
        std::ostringstream j;
        j << "{\"ok\":true,\"items\":[";
        bool firstF = true;
        // "auto" 入口：按真实预设表解析（不返回虚名）
        if (const auto* ap = rta::dsp::find_preset("poly-sinc-short-lp", srcFs >= 88200.0)) {
            emit_item(j, *ap, "auto", ap->name);
            firstF = false;
        }
        for (const auto& fp : rta::dsp::filter_presets()) {
            if (!firstF) j << ",";
            firstF = false;
            emit_item(j, fp, nullptr, nullptr);
        }
        j << "]}";
        return j.str();
    }

    // 设备能力：只让用户选设备真正支持的采样率（选了不支持的一播放就报错，体验很差）
    if (rq.path.rfind("/api/rates", 0) == 0) {
        ct = "application/json; charset=utf-8";
        const auto rqMap = preset_query(rq.path);
        const std::string qBackend = rqMap.count("backend") ? normalize_backend_id(rqMap.at("backend")) : std::string();
        const std::string savedBackend = normalize_backend_id(conf_get("backend", ""));
        const std::string effBackend = qBackend.empty() ? savedBackend : qBackend;
        const bool explicitDev = rqMap.count("device") && !rqMap.at("device").empty();
        if (effBackend == "upnp" && (qBackend == "upnp" || !explicitDev)) {
            const std::string upnpDev = rqMap.count("upnpdev") ? rqMap.at("upnpdev") : conf_get("upnpdev", "");
            int bits = std::atoi(conf_get("bits", "0").c_str());
            if (bits <= 0) bits = 24;
            rta::engine::DeviceCaps uc;
            probe_upnp_renderer_caps(upnpDev, bits, uc);
            std::ostringstream j;
            j << "{\"ok\":true,\"backend\":\"upnp\",\"device\":\"" << jesc(uc.deviceName)
              << "\",\"sysRate\":0,\"rates\":[";
            for (size_t i = 0; i < uc.rates.size(); ++i) { if (i) j << ","; j << uc.rates[i]; }
            j << "]}";
            return j.str();
        }
        std::string devId = rqMap.count("device") ? rqMap.at("device") : std::string();
        // 同一套带重试/缓存的探测：页面刚播完一首就拉列表时，同样会撞上端点重配置的瞬时空表。
        // 探测成功会刷新"上次成功列表"缓存，rate=max 在探测为空时可以据此沿用（RATEPROBE_STALE）。
        const auto rates = probe_exclusive_rates(devId, 24, 2);
        std::string dev = "默认音频设备";
        uint32_t sysRate = 0;
        CoreAudioProbeMockEntry caMock;
        if (lookup_coreaudio_mock_entry(devId, caMock)) {
            if (!caMock.name.empty()) dev = caMock.name;
            sysRate = caMock.rates.empty() ? 44100u : caMock.rates.front();
        } else {
            { std::string di; mac_find_dev(devId, dev, di); }
            for (const auto& d : mac_enum_devices())
                if (d.id == devId || (devId.empty() && d.isDefault)) { sysRate = d.nominalRate; break; }
        }
        std::ostringstream j;
        j << "{\"ok\":true,\"device\":\"" << jesc(dev) << "\",\"sysRate\":" << sysRate
          << ",\"rates\":[";
        for (size_t i = 0; i < rates.size(); ++i) { if (i) j << ","; j << rates[i]; }
        j << "]}";
        return j.str();
    }

    // ---------------- 官方推荐预设（2026-10-25 三档 → 2026-10-26 四档）----------------
    // GET  /api/preset/caps                     → 设备能力（只读探测：不开流、不抢设备）
    // POST /api/preset/apply?profile=…          → 探测 + 决策 + 落盘；返回 applied 与 notes
    //   profile ∈ {bitperfect, pcm, dsd, pcm2dsd}（pcm2dsd 是 2026-10-26 第 4 档）
    // 决策细节全在 engine/preset_profiles.h（纯函数、离线单测），这里只做 IO 与 JSON。
    // ⚠️ mac 事实：本平台的 DSD 通路**只有 DoP**（preset_probe_caps 的 dsdNative 恒 false），
    //    所以 pcm2dsd 档的 notes 只写 DoP 载波率，绝不出现「原生 / 1-bit 直送」。
    if (rq.path.rfind("/api/preset", 0) == 0) {
        ct = "application/json; charset=utf-8";
        if (rq.path.rfind("/api/preset/caps", 0) == 0) {
            const auto capsQ = preset_query(rq.path);
            const auto rf = capsQ.find("refresh");
            return preset_caps_json(rf != capsQ.end() && (rf->second == "1" || rf->second == "true"));
        }
        if (rq.path.rfind("/api/preset/apply", 0) == 0) return preset_apply_json(rq.path);
        rta::net::webui_set_status(400);
        return std::string("{\"ok\":false,\"error\":\"未知的预设端点：只支持 /api/preset/caps 与 "
                           "/api/preset/apply\"}");
    }

    // 拖拽兜底：浏览器拿不到真实路径时，把文件内容传上来，落到 exe 目录下的 uploads
    if (rq.path.rfind("/api/upload", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::string name = "upload.bin";
        const size_t qp = rq.path.find("?name=");
        if (qp != std::string::npos) name = urlDecode(rq.path.substr(qp + 6));
        std::string safe;
        for (char ch : name) {
            const unsigned char c = (unsigned char)ch;
            if (c < 0x20 || ch == '\\' || ch == '/' || ch == ':' || ch == '*' || ch == '?' ||
                ch == '"' || ch == '<' || ch == '>' || ch == '|') safe += '_';
            else safe += ch;
        }
        if (safe.empty()) safe = "upload.bin";
        if (!valid_utf8(safe)) return utf8_path_reject(name);   // F1：下方 fs::u8path(full) 消费
        std::error_code ec;
        const std::string dir = path_in_exe_dir("uploads");
        fs::create_directories(fs::u8path(dir), ec);
        const std::string full = dir + "/" + safe;
        std::ofstream of(fs::u8path(full), std::ios::binary | std::ios::trunc);
        if (!of) return "{\"ok\":false,\"error\":\"无法写入上传目录\"}";
        of.write(rq.body.data(), (std::streamsize)rq.body.size());
        of.close();
        return std::string("{\"ok\":true,\"path\":\"") + jesc(full) + "\",\"size\":" +
               std::to_string((long long)rq.body.size()) + "}";
    }

    // ---------------- ROADMAP P4b：输入采集与直通监听 API ----------------
    // 设备列表：含 loopback 端点标记、默认、混音率/声道/位深
    if (rq.path.rfind("/api/input/devices", 0) == 0 || rq.path.rfind("/api/indevices", 0) == 0) {
        ct = "application/json; charset=utf-8";
        // macOS：CoreAudio 输入设备（§13.13）。includeLoopback=true 时把回环端点一并列出，
        // loopback 字段如实反映设备属性（不再硬编码 false）。
        std::ostringstream j;
        j << R"({"ok":true,"devices":[)";
        bool first = true;
        for (const auto& d : rta::platform::CoreAudioInput::enumerate_capture(true)) {
            if (!first) j << ",";
            first = false;
            j << R"({"id":")" << jesc(d.id) << R"(",)"
              << R"("name":")" << jesc(d.name) << R"(",)"
              << R"("default":)" << (d.isDefault ? "true" : "false")
              << R"(,"loopback":)" << (d.isLoopback ? "true" : "false")
              << R"(,"mixRate":)" << d.mixRate
              << R"(,"mixChannels":)" << d.mixChannels
              << R"(,"mixBits":)" << d.mixBits << "}";
        }
        j << R"(],"note":"macOS 采集走 CoreAudio 输入；loopback=true 的端点通过 Process Tap 采集系统混音（需 macOS 14.2+ 与录音权限，且与严格独占输出互斥）"})";
        return j.str();
    }

    // 实时状态：{running, mode(record|monitor|null), device, rate, channels, seconds, frames, water, overflow, underflow, posClips, negClips, outFile, rmsDb, peakDb, error}
    if (rq.path.rfind("/api/input/state", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::lock_guard<std::mutex> lk(g_inputSession.mtx);
        std::ostringstream j;
        j << R"({"ok":true)";
        j << R"(,"running":)" << (g_inputSession.running.load() ? "true" : "false");
        j << R"(,"mode":")" << jesc(g_inputSession.mode) << R"(")";
        j << R"(,"device":")" << jesc(g_inputSession.device) << R"(")";
        j << R"(,"rate":)" << g_inputSession.rate;
        j << R"(,"channels":)" << g_inputSession.channels;
        j << R"(,"seconds":)" << g_inputSession.seconds;
        j << R"(,"frames":)" << g_inputSession.frames;
        j << R"(,"water":)" << g_inputSession.water;
        j << R"(,"overflow":)" << g_inputSession.overflow;
        j << R"(,"underflow":)" << g_inputSession.underflow;
        j << R"(,"posClips":)" << g_inputSession.posClips;
        j << R"(,"negClips":)" << g_inputSession.negClips;
        j << R"(,"outFile":")" << jesc(g_inputSession.outFile) << R"(")";
        j << R"(,"rmsDb":)" << g_inputSession.rmsDb;
        j << R"(,"peakDb":)" << g_inputSession.peakDb;
        j << R"(,"error":")" << jesc(g_inputSession.error) << R"(")";
        j << "}";
        return j.str();
    }

    // 启动采集：POST /api/input/start（macOS §13.13：CoreAudioInput）
    // 参数语义与 Windows 版一致：mode=record|monitor|null、dev、seconds、out、inject、src=null
    if (rq.path.rfind("/api/input/start", 0) == 0) {
        ct = "application/json; charset=utf-8";
        auto parseParams = [](const rta::net::HttpRequest& req) {
            std::map<std::string, std::string> m;
            auto trim = [](std::string s) {
                while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
                size_t p = 0;
                while (p < s.size() && (s[p] == '\r' || s[p] == '\n' || s[p] == ' ' || s[p] == '\t')) p++;
                return s.substr(p);
            };
            auto parseStr = [&](const std::string& str) {
                std::istringstream is(str);
                std::string tok;
                while (std::getline(is, tok, '&')) {
                    tok = trim(tok);
                    if (tok.empty()) continue;
                    const size_t e = tok.find('=');
                    if (e == std::string::npos) m[trim(urlDecode(tok))] = "1";
                    else m[trim(urlDecode(tok.substr(0, e)))] = trim(urlDecode(tok.substr(e + 1)));
                }
            };
            const size_t q = req.path.find('?');
            if (q != std::string::npos) parseStr(req.path.substr(q + 1));
            if (!req.body.empty()) parseStr(req.body);
            return m;
        };
        auto params = parseParams(rq);   // 非 const：operator[] 按语义需要
        if (g_inputSession.running.load())
            return R"({"ok":false,"error":"设备忙：采集已在运行中"})";
        g_inputSession.reap();

        std::string mode = "record";
        if (params.count("mode")) mode = params["mode"];
        std::string src = params.count("src") ? params["src"] : "";
        if (src == "null" && (!params.count("mode") || params["mode"] == "null")) mode = "null";
        if (mode != "record" && mode != "monitor" && mode != "null")
            return R"({"ok":false,"error":"不支持的采集模式（仅支持 record/monitor/null）"})";
        // 参数名防呆（与 Windows 版同规：形似设备的键名收到但未生效会静默回落，拒绝）
        for (const auto& kv : params) {
            if (kv.first == "device" || kv.first == "deviceId" || kv.first == "devid")
                return R"({"ok":false,"error":"参数名应为 dev（不是 )" + jesc(kv.first) + R"()；已拒绝以免静默回落默认设备"})";
        }
        std::string dev = params.count("dev") ? params["dev"] : "";
        bool loopback = (params.count("loopback") && (params["loopback"] == "1" || params["loopback"] == "true"));
        double seconds = params.count("seconds") ? std::strtod(params["seconds"].c_str(), nullptr) : 0.0;
        if (seconds < 0.0 || std::isnan(seconds)) seconds = 0.0;
        if (seconds > 86400.0) seconds = 86400.0;
        std::string outFile = params.count("out") ? params["out"] : "";
        if (!outFile.empty() && !valid_utf8(outFile)) return utf8_path_reject(outFile);
        double injectFreq = 1000.0, injectAmp = 0.001;
        if (params.count("inject")) {
            const std::string inj = params["inject"];
            const size_t colon = inj.find(':');
            if (colon != std::string::npos) {
                injectFreq = std::strtod(inj.substr(0, colon).c_str(), nullptr);
                injectAmp = std::strtod(inj.substr(colon + 1).c_str(), nullptr);
            } else injectFreq = std::strtod(inj.c_str(), nullptr);
        }

        if (src != "null" && mode != "null") {
            const auto allDevs = rta::platform::CoreAudioInput::enumerate_capture(true);
            if (loopback && dev.empty()) {
                if (::rl_loopback_supported() != 1)
                    return R"({"ok":false,"error":"系统混音回环不可用：需要 macOS 14.2+（本机不支持 Process Tap）"})";
                dev = rta::platform::kLoopbackDeviceId;
            } else if (!dev.empty()) {
                bool found = false;
                bool matchedLoopback = false;
                for (const auto& d : allDevs) {
                    if (d.id == dev || d.name == dev || d.name.find(dev) != std::string::npos) {
                        found = true;
                        matchedLoopback = d.isLoopback;
                        dev = d.id;   // 名字/子串统一归一成精确 id（如 __system_loopback__）
                        break;
                    }
                }
                if (!found) {
                    if (dev == rta::platform::kLoopbackDeviceId && ::rl_loopback_supported() != 1)
                        return R"({"ok":false,"error":"系统混音回环不可用：需要 macOS 14.2+（本机不支持 Process Tap）"})";
                    return R"({"ok":false,"error":"打开采集端点失败: 未找到指定的输入设备 [)" + jesc(dev) + R"(]"})";
                }
                if (loopback && !matchedLoopback)
                    return R"({"ok":false,"error":"指定设备不是系统混音回环端点 [)" + jesc(dev) + R"(]"})";
                if (matchedLoopback) loopback = true;
            }
        }

        double bufMs = 200.0;
        if (params.count("inbuf") && !params["inbuf"].empty()) {
            const double reqBuf = std::strtod(params["inbuf"].c_str(), nullptr);
            if (std::isfinite(reqBuf) && reqBuf > 0.0)
                bufMs = std::max(10.0, std::min(1000.0, reqBuf));
        }
        rta::platform::MacCaptureConfig cfg;
        cfg.deviceId = dev;
        cfg.srcNull = (src == "null" || mode == "null");
        cfg.injectFreq = injectFreq;
        cfg.injectAmp = injectAmp;
        cfg.paced = true;
        cfg.bufferMs = bufMs;
        if (cfg.srcNull && seconds > 0.0) cfg.targetFrames = (size_t)(seconds * 48000.0);

        auto cap = std::make_shared<rta::platform::CoreAudioInput>();
        if (!cap->open(cfg)) {
            std::string err = cap->last_error();
            if (err.empty()) err = "打开采集端点失败: 无法打开目标采集设备或设备无输入流";
            return R"({"ok":false,"error":")" + jesc(err) + R"("})";
        }
        std::shared_ptr<CoreAudioSink> monitorOut;
        if (mode == "monitor" && !cfg.srcNull) {
            monitorOut = std::make_shared<CoreAudioSink>();
            SinkOpenOpts mo;
            mo.bufferMs = 120;                     // 空 device = 系统默认输出
            if (!monitorOut->open(mo, cap->rate(), cap->channels(), 24)) {
                monitorOut.reset();
                cap->close();
                return R"({"ok":false,"error":"直通监听打开输出设备失败（默认输出不可用）"})";
            }
            if (!monitorOut->start()) {
                monitorOut.reset();
                cap->close();
                return R"({"ok":false,"error":"直通监听启动输出失败"})";
            }
        }
        if (!cap->start()) {
            if (monitorOut) monitorOut->close();
            cap->close();
            return R"({"ok":false,"error":"启动采集流失败: ")" + jesc(cap->last_error()) + R"("})";
        }
        {
            std::lock_guard<std::mutex> lk(g_inputSession.mtx);
            g_inputSession.mode = mode;
            g_inputSession.device = dev.empty() ? "默认输入设备" : dev;
            g_inputSession.rate = cap->rate();
            g_inputSession.channels = cap->channels();
            g_inputSession.seconds = 0.0;
            g_inputSession.frames = 0;
            g_inputSession.water = 0.0;
            g_inputSession.overflow = 0;
            g_inputSession.underflow = 0;
            g_inputSession.posClips = 0;
            g_inputSession.negClips = 0;
            g_inputSession.outFile = (mode == "record") ? outFile : "";
            g_inputSession.rmsDb = -999.0;
            g_inputSession.peakDb = -999.0;
            g_inputSession.error.clear();
            g_inputSession.stopFlag.store(false);
            g_inputSession.running.store(true);
        }
        {
            std::lock_guard<std::mutex> lk(g_inputSession.joinMtx);
            g_inputSession.th = std::thread(input_worker_mac, cap, monitorOut, mode, outFile, seconds);
        }
        return R"({"ok":true})";
    }

    // 停止采集：POST /api/input/stop
    if (rq.path.rfind("/api/input/stop", 0) == 0) {
        ct = "application/json; charset=utf-8";
        g_inputSession.stop();
        return R"({"ok":true})";
    }

    // Structured UI telemetry: never persist input values, free-form messages or stacks.
    if (path_no_query(rq.path) == "/api/ui/events") {
        ct = "application/json; charset=utf-8";
        if (rq.method == "GET") {
            std::string j = "{\"ok\":true,\"schema\":1,\"case_id\":\"" + jesc(diag_case_id()) + "\",\"events\":[";
            const auto events = diag_ui_log().recent(20);
            for (size_t i = 0; i < events.size(); ++i) { if (i) j += ","; j += rta::diag::event_to_json(events[i]); }
            return j + "],\"count\":" + std::to_string(events.size()) + "}";
        }
        if (rq.method != "POST") { rta::net::webui_set_status(405); return "{\"ok\":false}"; }
        if (rq.body.size() > 32768) { rta::net::webui_set_status(413); return "{\"ok\":false,\"error\":\"telemetry batch too large\"}"; }
        const auto batch = rta::net::json_parse(rq.body);
        if (batch["events"].type != rta::net::Json::Arr || batch["events"].size() > 200) {
            rta::net::webui_set_status(400); return "{\"ok\":false,\"error\":\"invalid telemetry batch\"}";
        }
        static const std::set<std::string> kinds = {"action", "error", "nav", "api"};
        static const std::set<std::string> names = {"help_open", "diag_export", "diag_upload", "fb_send", "settings_open", "view_switch", "play", "pause", "stop", "skip", "seek", "queue_add", "queue_remove"};
        static const std::set<std::string> routes = {"albums", "artists", "tracks", "queue", "settings", "settings:diag", "np", "folders", "search"};
        size_t stored = 0;
        for (const auto& row : batch["events"].arr) {
            const std::string kind = row["evt"].s();
            if (!kinds.count(kind)) continue;
            rta::diag::Event e;
            e.evt = "ui." + kind; e.set_stage(rta::diag::Stage::Ui); e.rid = rid_current();
            const std::string code = row["code"].s();
            if (code == "UI_EXC" || code == "UI_REJ") e.set_code(rta::diag::find_code("ui.script_error"));
            else if (code == "UI_API_FAIL") e.set_code(rta::diag::find_code("ui.request_failed"));
            if (names.count(row["name"].s())) e.str("name", row["name"].s());
            if (routes.count(row["route"].s())) e.str("route", row["route"].s());
            std::string path = path_no_query(row["path"].s());
            if (path.rfind("/api/", 0) == 0 && path.size() < 80 && path.find_first_not_of("/abcdefghijklmnopqrstuvwxyz0123456789_-") == std::string::npos) e.str("path", path);
            const std::string where = row["where"].s();
            if (where.rfind("app.js:", 0) == 0 && where.size() < 30 && where.find_first_not_of("0123456789:", 7) == std::string::npos) e.str("where", where);
            e.num("status", std::clamp((int)row["status"].n(), 0, 599));
            e.num("dur", std::clamp((long long)row["dur"].n(), 0ll, 3600000ll));
            if (diag_ui_log().write(e)) ++stored;
        }
        return "{\"ok\":true,\"case_id\":\"" + jesc(diag_case_id()) + "\",\"stored\":" + std::to_string(stored) + "}";
    }

    // ---------------- 导出诊断：一个压缩包（2026-10-22 功能3）----------------
    // ★ 顺序很重要：本块必须排在 /api/diag 之前。两个端点都用 rfind(prefix,0)==0
    //   前缀匹配，"diagzip" 也满足 "/api/diag" 的前缀 —— 放在后面就永远进不来
    //   （2026-10-22 实测：下载回来的是 JSON 不是 ZIP，Expand-Archive 报
    //   "找不到中央目录结尾记录"，第一 4 字节是 7B 22 6F 6B = {"ok）。
    // 用户原话：「其实就是个 log，最好直接导出一个压缩包或一个整体的文件，不要用户
    // 单独找 rlplayer-diag.json / rlplayer-playback.log / launcher.log 三份文件」。
    //
    // 打包方式：本进程内存里生成 STORE(不压缩) ZIP（src/net/zipstore.h）。
    //   ✗ 不调 PowerShell Compress-Archive —— 这是分发给用户的程序，用户机器上不保证有。
    //   ✗ 不引第三方库 —— 项目零压缩依赖，且要过分发兼容门禁。
    //   ✓ 自己写几十行：本地头 + 数据 + 中央目录 + EOCD，每文件 CRC32。
    //
    // ★ 红线：包内【绝不能有 api key】。两道保险：
    //   ① 逐条内容都过 redact_secrets()（F-7 2026-10-27 起 = src/net/feedback_redact.h 的
    //      rta::feedback::redact()，9 条规则，可离线单测；README.txt 自己也过一遍，
    //      不给任何条目开例外 —— 见该文件头注释与 tests/test_feedback_redact.cpp）；
    //   ② 只挑【已知文件名】，绝不整目录打包（避免把 rlplayer-llm.conf 之类带 key
    //      的配置文件顺手塞进去）。白名单在下面 kFiles 里写死。
    // 2026-10-26（邮件反馈通道）：把诊断包**保存到约定临时目录**，供页面随后把路径
    // 交给原生壳作为邮件附件。
    //
    // 为什么需要这个端点：浏览器/WebView 里的页面**无法**直接往 $TMPDIR 写文件（沙箱），
    // 而邮件附件必须是一个真实文件路径。所以由服务端代写。
    //
    // 安全（三道）：
    //   ① 目标目录固定为 $TMPDIR/rlplayer-feedback（不接受页面指定目录）；
    //   ② 文件名只允许 [A-Za-z0-9._-]，不接受 '/' 与 '..'；后缀强制 .zip；
    //   ③ 失败一律返回 ok:false + 原因，不返回半成品。
    //
    // ⚠️ 顺序：必须排在 "/api/diag" 之前。后端用 rfind(prefix,0)==0 做前缀匹配，
    //    "/api/diag/save" 也满足 "/api/diag" 的前缀 ⟹ 放后面就永远进不来
    //    （"diagzip" 当年就踩过一模一样的坑，见上面 diagzip 的注释）。
    if (rq.path.rfind("/api/diag/save", 0) == 0) {
        ct = "application/json";
        std::string name = "rlplayer-diag.zip";
        // 允许 ?name=xxx.zip 指定文件名（只取 basename，且过滤危险字符）
        const size_t qpos = rq.path.find('?');
        if (qpos != std::string::npos) {
            const std::string qs = rq.path.substr(qpos + 1);
            const std::string key = "name=";
            const size_t kp = qs.find(key);
            if (kp != std::string::npos) {
                std::string v = qs.substr(kp + key.size());
                const size_t amp = v.find('&');
                if (amp != std::string::npos) v = v.substr(0, amp);
                // 取 basename：截掉最后一个 '/' 之前
                const size_t sl = v.find_last_of('/');
                if (sl != std::string::npos) v = v.substr(sl + 1);
                if (!v.empty()) name = v;
            }
        }
        // 字符白名单 + 强制 .zip 后缀
        std::string clean;
        for (char ch : name) {
            const unsigned char u = (unsigned char)ch;
            if ((u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') ||
                (u >= '0' && u <= '9') || u == '.' || u == '_' || u == '-') {
                clean.push_back(ch);
            }
        }
        if (clean.empty() || clean == "." || clean == "..") clean = "rlplayer-diag.zip";
        if (clean.size() < 4 || clean.compare(clean.size() - 4, 4, ".zip") != 0) clean += ".zip";
        if (rq.body.empty()) return std::string("{\"ok\":false,\"error\":\"请求体为空（需要诊断包 zip 字节）\"}");
        // 校验 ZIP 头 PK\\x03\\x04：别把兜底 JSON 当包存盘（与前端 exportDiagZip 同一判据）
        if (rq.body.size() < 22 || (unsigned char)rq.body[0] != 0x50 ||
            (unsigned char)rq.body[1] != 0x4B || (unsigned char)rq.body[2] != 0x03 ||
            (unsigned char)rq.body[3] != 0x04) {
            return std::string("{\"ok\":false,\"error\":\"不是合法 ZIP（缺少 PK 头）\"}");
        }
        // 目录固定为 <temp>/rlplayer-feedback，与原生壳的 rta::feedback::diagnostic_temp_root()
        // **必须一致**（那是邮件附件校验的 root；不一致会导致附件被壳拒绝）。
        // 这里直接用平台层 temp_dir_utf8() 拼，而不是调 rta::feedback::* ——
        // 那些函数定义在 mac_feedback.mm（ObjC++），rtaweb 不链接它（CLI 不需要发邮件）。
        std::string tdir = rta::platform::temp_dir_utf8();
        if (tdir.empty()) return std::string("{\"ok\":false,\"error\":\"临时目录不可用\"}");
        while (!tdir.empty() && tdir.back() == '/') tdir.pop_back();
        const std::string dir = tdir + "/rlplayer-feedback";
        ::mkdir(dir.c_str(), 0700);   // 已存在则忽略（EEXIST）
        const std::string full = dir + "/" + clean;
        FILE* fp = std::fopen(full.c_str(), "wb");
        if (!fp) return std::string("{\"ok\":false,\"error\":\"无法写入临时目录\"}");
        const size_t wn = std::fwrite(rq.body.data(), 1, rq.body.size(), fp);
        std::fclose(fp);
        if (wn != rq.body.size()) {
            std::remove(full.c_str());
            return std::string("{\"ok\":false,\"error\":\"写入不完整，已删除\"}");
        }
        std::string j = "{\"ok\":true,\"path\":\"";
        j += full;
        j += "\",\"size\":";
        j += std::to_string((long long)wn);
        j += "}";
        return j;
    }
    if (path_no_query(rq.path) == "/api/diag/channels") {
        ct = "application/json; charset=utf-8";
        if (!rq.method.empty() && rq.method != "GET") {
            rta::net::webui_set_status(405);
            return "{\"ok\":false,\"error\":\"method not allowed\"}";
        }
        rta::net::webui_set_status(200);
        return diag_channels_probe_json();
    }
    if (path_no_query(rq.path) == "/api/diagzip") {
        ct = "application/zip";
        auto result = diag_bundle_assemble(diag_bundle_spec(), diag_bundle_items());
        if (!result.ok || result.over_budget) {
            ct = "application/json";
            rta::net::webui_set_status(500);
            return "{\"ok\":false,\"code\":\"diag.package_incomplete\",\"error\":\"" + jesc(result.err.empty() ? "诊断包超过预算" : result.err) + "\"}";
        }
        const std::string z = rta::diag::zip_of(result);
        if (z.size() >= rta::diag::kPackageMaxBytes) {
            ct = "application/json; charset=utf-8";
            rta::net::webui_set_status(500);
            return "{\"ok\":false,\"code\":\"diag.package_too_large\",\"error\":\"诊断包超过 8 MB 硬上限\",\"size\":" + std::to_string((long long)z.size()) + "}";
        }
        return z;
    }

    // 2026-11-11：单文件 JSON 诊断（反馈后台上传同款；rtaweb 里也方便直接用脚本读，
    // 不必先解 ZIP）。结构与配套判据见 src/diag/bundle.h 的 bundle_json() +
    // tests/test_diag_bundle_json.cpp。
    if (path_no_query(rq.path) == "/api/diagjson") {
        ct = "application/json; charset=utf-8";
        auto jsonSpec = diag_bundle_spec();
        jsonSpec.budget_bytes = kFeedbackJsonBudgetBytes;
        auto result = diag_bundle_assemble(jsonSpec, diag_bundle_items());
        if (!result.ok || result.over_budget) {
            rta::net::webui_set_status(500);
            return "{\"ok\":false,\"code\":\"diag.package_incomplete\",\"error\":\"" + jesc(result.err.empty() ? "诊断包超过预算" : result.err) + "\"}";
        }
        std::string out = rta::diag::bundle_json(result);
        if (out.empty()) {
            rta::net::webui_set_status(500);
            return "{\"ok\":false,\"code\":\"diag.json_unavailable\",\"error\":\"诊断包无法序列化为 JSON\"}";
        }
        if (out.size() >= rta::diag::kPackageMaxBytes) {
            rta::net::webui_set_status(500);
            return "{\"ok\":false,\"code\":\"diag.package_too_large\",\"error\":\"诊断 JSON 超过 8 MB 硬上限\",\"size\":" + std::to_string((long long)out.size()) + "}";
        }
        return out;
    }

    if (path_no_query(rq.path) == "/api/diag") {
        ct = "application/json; charset=utf-8";
        return diag_snapshot_json(true);
    }

    // 应用标识：启动器用它区分"本程序的实例"和"别的程序占了这个端口"
    if (rq.path.rfind("/api/ping", 0) == 0) {
        ct = "application/json; charset=utf-8";
        return std::string("{\"ok\":true,\"app\":\"RLPlayer\",\"version\":\"") + RLPLAYER_VERSION + "\"}";
    }

    // GPU 后端实际情况：后端 DLL 与 HIP 运行库是否在本目录、当前能不能用
    // （设置页要用它把"AMD"标成可用或未构建，而不是让用户选了才发现没后端）
    if (rq.path.rfind("/api/gpu", 0) == 0) {
        ct = "application/json; charset=utf-8";
        // 2026-10-25（Apple Metal GPU 加速落地）：macOS 唯一的 GPU 后端是 Metal，
        // 产物是 librtagpu.dylib（tools/build_gpu_metal_mac.sh 构建，随包内置）。
        //
        // 两个字段必须分开报，不能合成一个（用户 261024-01 #7 的教训：把"文件在不在"
        // 和"本机真能不能跑"混成一个字段，会让用户看到「后端已就位」却实际走 CPU）：
        //   metal       = 动态库存在且加载成功
        //   metalUsable = 真跑过一次平凡 kernel（rta_gpu_available()==1），真的能跑
        // 注意 GpuBridge::available() 本身就是"加载成功 && rta_gpu_available()==1"，
        // 所以这里两者同值；保留两个字段是为了让前端语义清晰、且将来若要区分
        // "文件在但 kernel 编不出来"时不必改契约。
        // amd/cuda/hip 保留为恒 false：本平台没有对应后端，但字段不能删 ——
        // 老前端仍在读，删字段会让它们拿到 undefined 而误判。
        const bool metal = rta::dsp::GpuBridge::instance().available();
        std::ostringstream j;
        j << "{\"ok\":true"
          << ",\"vendor\":\"" << jesc(rta::dsp::gpu_vendor()) << "\""
          << ",\"metal\":" << (metal ? "true" : "false")
          << ",\"metalUsable\":" << (metal ? "true" : "false")
          << ",\"amd\":false"
          << ",\"cuda\":false"
          << ",\"cudaUsable\":false"
          << ",\"hip\":false"
          << ",\"available\":" << (metal ? "true" : "false")
          << ",\"status\":\"" << jesc(rta::dsp::GpuBridge::instance().status()) << "\"}";
        return j.str();
    }

    if (rq.path.rfind("/api/net", 0) == 0) {
        ct = "application/json; charset=utf-8";
        char hn[256] = {0};
        gethostname(hn, sizeof(hn) - 1);
        std::string ip;
        hostent* he = gethostbyname(hn);
        if (he && he->h_addr_list && he->h_addr_list[0]) {
            in_addr a; std::memcpy(&a, he->h_addr_list[0], 4);
            ip = inet_ntoa(a);
        }
        // 2026-10-25（单进程合并）：多一个 http 字段如实告诉界面「这个端口到底有没有人在听」。
        // 单进程 embedded 形态下是 false —— 界面据此显示「进程内直连（无本地端口）」，
        // 而不是渲染一个连不上的 http://127.0.0.1:8899/ 。port 字段保留（配置/诊断仍要看它）。
        const bool httpOn = g_httpListening.load();
        std::ostringstream j;
        j << "{\"ok\":true,\"port\":" << g_uiPort << ",\"ip\":\"" << jesc(ip) << "\""
          << ",\"lan\":" << (g_lanOn ? "true" : "false")
          << ",\"http\":" << (httpOn ? "true" : "false") << "}";
        return j.str();
    }

    if (rq.path.rfind("/api/signal", 0) == 0) {
        ct = "application/json; charset=utf-8";
        const auto cs = rta::net::CastManager::instance().get_state();
        if (cs.running) {
            const bool ap = rta::net::CastManager::is_airplay_dev(cs.device);
            const auto castUpDec = current_cast_upsample_from_conf();
            const bool castForceEff = castUpDec.applyUpsample && (conf_get("cast_upsample_force", "0") == "1");
            std::ostringstream live;
            live << "{\"ok\":true,\"path\":{\"src\":\"" << jesc(cs.sourceFile) << "\""
                 << ",\"codec\":\"" << jesc(rta::audio::lowerExt(cs.sourceFile)) << "\""
                 << ",\"inRate\":" << cs.sourceRate << ",\"inBits\":" << cs.sourceBits
                 << ",\"inCh\":" << cs.sourceChannels << ",\"dur\":" << cs.durationSec
                 << ",\"outRate\":" << cs.sampleRate << ",\"outBits\":" << cs.bits
                 << ",\"outCh\":" << (ap ? 2 : cs.sourceChannels)
                 << ",\"device\":\"" << jesc(cs.device) << "\""
                 << ",\"transport\":\"" << (ap ? "airplay" : "upnp") << "\""
                 << ",\"outMode\":\"" << (ap ? "airplay" : "upnp") << "\""
                 << ",\"sharedOnly\":true,\"bitPerfect\":\"no\""
                 << ",\"bitPerfectWhy\":\"Remote output has not been verified bit-for-bit\""
                 << ",\"latencyKnown\":" << (cs.latencyKnown ? "true" : "false")
                 << ",\"latencyMs\":" << cs.latencyMs
                 << ",\"latencySource\":\"" << jesc(cs.latencySource) << "\""
                 << ",\"resample\":" << (cs.resampled ? "true" : "false")
                 << ",\"upsampleApplied\":" << (cs.upsampleApplied ? "true" : "false")
                 << ",\"upsampleForced\":" << (cs.upsampleForced ? "true" : "false")
                 << ",\"servedRate\":" << cs.servedRate
                 << ",\"servedFilter\":\"" << jesc(cs.servedFilter) << "\""
                 << ",\"servedBits\":" << cs.servedBits
                 << ",\"upsampleNote\":\"" << jesc(cs.upsampleNote) << "\""
                 << ",\"prepPercent\":" << cs.prepPercent
                 << ",\"prepFramesDone\":" << cs.prepFramesDone
                 << ",\"prepFramesTotal\":" << cs.prepFramesTotal
                 << ",\"castUpsample\":" << (castUpDec.applyUpsample ? "true" : "false")
                 << ",\"castUpsampleFollowsPlayback\":true"
                 << ",\"castUpsampleForce\":" << (castForceEff ? "true" : "false")
                 << ",\"castCeiling\":" << get_cast_upsample_ceiling()
                 // 投放走的是「解码 → 供源/推流」，不经过播放器的升频/EQ/IR/音量链。
                 // 静默忽略用户设置是最坏的形态：这里把事实交给界面去说清楚。
                 << ",\"castDspBypass\":true"
                 << ",\"requestedRate\":\"" << jesc(conf_get("rate", "")) << "\""
                 << ",\"filter\":\"" << jesc(conf_get("filter", "poly-sinc-tight-lp")) << "\""
                 << ",\"convGpu\":false"
                 << ",\"gpuResample\":" << (cs.gpuResample ? "true" : "false")
                 << ",\"gpuUsed\":" << (cs.gpuResample ? "true" : "false")
                 << ",\"volume\":" << cs.currentVolumeDb
                 << ",\"note\":\"" << jesc(cs.warning) << "\"}}";
            return live.str();
        }
        std::lock_guard<std::mutex> lk(ps.mtx);
        if (ps.signal.empty()) return "{\"ok\":false}";
        const long long dspCnt = ps.dspChunks.load();
        const long long dspTotUs = ps.dspTotalUs.load();
        const double avgDspBlockMs = dspCnt > 0 ? (double)dspTotUs / (dspCnt * 1000.0) : 0.0;
        const double totalDspMs = (double)dspTotUs / 1000.0;
        std::string s = ps.signal;
        if (!s.empty() && s.back() == '}') {
            s.pop_back();
            std::ostringstream dyn;
            dyn << ",\"dspBlockMs\":" << avgDspBlockMs
                << ",\"dspTotalMs\":" << totalDspMs
                << ",\"dspChunkUs\":" << ps.dspChunkUs.load()
                << ",\"scanMs\":" << Library::instance().lastScanMs()
                // 2026-10-24（用户 261024-04 #8）：路径上的 GPU 事实（**实测**，不是设置项）。
                //   convGpu     = 本次 IR 卷积真的走了 GPU（CPU 回落/无 IR/无 DLL ⟹ false）
                //   gpuResample = 本次升频真的走了 GPU（不重采样 ⟹ false）
                //   gpuUsed     = 二者之一（旧字段 irGpu 仍是"用户勾了卷积走 GPU"的设置值，
                //                 两者并存：irGpu=true & convGpu=false 表示勾了但没跑起来）
                << ",\"convGpu\":" << (ps.gpuConvUsed.load() ? "true" : "false")
                << ",\"gpuResample\":" << (ps.gpu ? "true" : "false")
                << ",\"gpuUsed\":" << ((ps.gpu || ps.gpuConvUsed.load()) ? "true" : "false")
                << "}";
            s += dyn.str();
        }
        return "{\"ok\":true,\"path\":" + s + "}";
    }

    if (rq.path.rfind("/api/rescan", 0) == 0) {
        // 与 /api/lib/scan 同一语义（1.1.1.4）：已在扫时如实回 started=false
        if (!Library::instance().startScan(true))
            return "{\"ok\":true,\"started\":false,\"reason\":\"already-scanning\"}";
        return "{\"ok\":true,\"started\":true}";
    }

    if (rq.path.rfind("/api/quit", 0) == 0 || rq.path.rfind("/api/shutdown", 0) == 0) {
        g_exitReq.store(true);
        set_shutdown_flag();
        return "{\"ok\":true}";
    }

    if (rq.path.rfind("/api/dbg", 0) == 0) {
        ct = "text/plain; charset=utf-8";
        std::lock_guard<std::mutex> lk(g_logMx);
        std::string s;
        for (auto& l : g_log) { s += l; s += "\n"; }
        return s;
    }

    if (rq.path.rfind("/api/recent", 0) == 0) {
        ct = "application/json; charset=utf-8";
        std::ifstream f(path_in_exe_dir("rlplayer-recent.txt"));
        std::ostringstream j;
        j << "{\"ok\":true,\"items\":[";
        std::string line;
        bool first = true;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            std::vector<std::string> f4;
            size_t s = 0;
            for (size_t k = 0; k <= line.size(); ++k)
                if (k == line.size() || line[k] == '\t') { f4.push_back(line.substr(s, k - s)); s = k + 1; }
            if (f4.size() < 4) continue;
            if (!first) j << ",";
            first = false;
            j << "{\"path\":\"" << jesc(f4[0]) << "\",\"title\":\"" << jesc(f4[1])
              << "\",\"artist\":\"" << jesc(f4[2]) << "\",\"album\":\"" << jesc(f4[3]) << "\"}";
        }
        j << "]}";
        return j.str();
    }

    if (rq.path.rfind("/api/volume", 0) == 0) {
        ct = "application/json; charset=utf-8";
        const size_t q = rq.path.find("?db=");
        if (q == std::string::npos) {
            rta::net::webui_set_status(400);
            return "{\"ok\":false,\"error\":\"缺少 db 参数：必须明确提供 -120..+20 dB 音量\"}";
        }
        double db = 0.0;
        {
            const std::string raw = urlDecode(rq.path.substr(q + 4));
            if (!parse_num_strict(raw, db)) {
                rta::net::webui_set_status(400);
                return "{\"ok\":false,\"error\":\"db 参数非法：必须是有限数字（范围 -120..+20 dB）\"}";
            }
            if (db > 20.0) db = 20.0;
            if (db < -120.0) db = -120.0;
        }
        // Global setting: serialize persistence before publishing the live value.
        static std::mutex volumeRequestMutex;
        std::lock_guard<std::mutex> volumeRequestLock(volumeRequestMutex);
        {
            std::lock_guard<std::mutex> volumeLock(ps.mtx);
            if (ps.playing.load() && ps.rawVolumeLocked && db != 0.0) {
                rta::net::webui_set_status(409);
                return "{\"ok\":false,\"error\":\"原始 DSD 码流不支持软件音量；请使用设备音量，或切换到支持音量处理的 DoP。\",\"volumeWritable\":false,\"rawVolumeLocked\":true,\"db\":0}";
            }
        }
        std::string volumeError;
        if (!conf_merge_write({{"volume", std::to_string(db)}}, volumeError)) {
            rta::net::webui_set_status(500);
            return std::string("{\"ok\":false,\"error\":\"保存全局音量失败：") + jesc(volumeError) + "\"}";
        }
        {
            std::lock_guard<std::mutex> volumeLock(ps.mtx);
            if (!write_live_volume_locked(db)) {
                rta::net::webui_set_status(409);
                return "{\"ok\":false,\"error\":\"播放通路已切换为原始 DSD，音量设置保留供后续 PCM 播放使用\"}";
            }
        }
        {
            std::lock_guard<std::mutex> lk(g_paramsMtx);
            g_params.volume = db;
        }
        const auto castStVol = rta::net::CastManager::instance().get_state();
        if (g_upnpPlayer.load() || castStVol.running) {
            if (!rta::net::CastManager::instance().volume_supported()) {
                return "{\"ok\":false,\"upnp\":true,\"error\":\"该渲染器未提供 RenderingControl 服务，无法调整音量（请在渲染器端调节）\"}";
            }
            rta::net::CastManager::instance().set_volume_db(db);
            char nb[32];
            std::snprintf(nb, sizeof(nb), "%.6f", db);
            return std::string("{\"ok\":true,\"db\":") + nb + ",\"upnp\":true,\"volumeWritable\":true,\"rawVolumeLocked\":false}";
        }
        {
            std::lock_guard<std::mutex> slk(g_activeSinkMtx);
            if (!g_activeDop.load()) {
                if (OutSink* s = g_activeSink.load()) {
                    s->set_live_gain_db(db - ps.startDb.load());
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk(ps.mtx);
            if (ps.playing.load()) {
                if (ps.bpInputsKnown) {
                    auto inputs = ps.bpInputs;
                    inputs.volumeDb = db;
                    inputs.gainNotUnity = std::abs(db) > 1e-9;
                    {
                        std::lock_guard<std::mutex> slk(g_activeSinkMtx);
                        if (auto* ca = dynamic_cast<CoreAudioSink*>(g_activeSink.load()))
                            inputs.gainNotUnity = std::abs(ca->render_gain() - 1.0) > 1e-12;
                    }
                    const auto verdict = rta::audio::bp_verdict(inputs);
                    auto replaceText = [&](const char* key, const std::string& oldValue, const std::string& value) {
                        const std::string from = std::string("\"") + key + "\":\"" + jesc(oldValue) + "\"";
                        const std::string to = std::string("\"") + key + "\":\"" + jesc(value) + "\"";
                        if (auto at = ps.signal.find(from); at != std::string::npos) ps.signal.replace(at, from.size(), to);
                    };
                    replaceText("bitPerfect", ps.bpState, verdict.state);
                    replaceText("bitPerfectWhy", ps.bpWhy, verdict.why);
                    ps.bpInputs = inputs;
                    ps.bpState = verdict.state;
                    ps.bpWhy = verdict.why;
                }
                if (!ps.signal.empty()) {
                    const double cleanDb = (db == 0.0) ? 0.0 : db;
                    std::ostringstream volOs;
                    volOs << cleanDb;
                    std::string volText = volOs.str();
                    if (volText == "-0") volText = "0";
                    replace_json_top_number(ps.signal, "volume", volText);
                }
            }
        }
        char nb[32];
        std::snprintf(nb, sizeof(nb), "%.6f", db);
        return std::string("{\"ok\":true,\"db\":") + nb + ",\"volumeWritable\":true,\"rawVolumeLocked\":false}";
    }

    if (rq.path.rfind("/api/loop?", 0) == 0) {
        ct = "application/json; charset=utf-8";
        const auto id = query_value(rq.path, "id");
        const bool clear = query_value(rq.path, "clear") == "1";
        double start = 0, end = 0;
        std::lock_guard lock(g_trackLoop.mutex);
        if (id.empty() || id != g_trackLoop.id) {
            rta::net::webui_set_status(409);
            return "{\"ok\":false,\"error\":\"playback_session_changed\"}";
        }
        if (!clear && (!parse_num_strict(query_value(rq.path, "start"), start) ||
            !parse_num_strict(query_value(rq.path, "end"), end) ||
            start < 0 || end > 1 || (end - start) * g_trackLoop.duration < .5)) {
            rta::net::webui_set_status(400);
            return "{\"ok\":false,\"error\":\"invalid_playback_loop\"}";
        }
        g_trackLoop.range = {start, end};
        if (!clear) ps.seekReq.store(start);
        return "{\"ok\":true}";
    }

    if (rq.path.rfind("/api/seek", 0) == 0) {
        ct = "application/json; charset=utf-8";
        double frac = 0.0;
        const size_t q = rq.path.find("?pos=");
        if (q != std::string::npos) frac = atof(rq.path.c_str() + q + 5);
        if (frac < 0.0) frac = 0.0;
        if (frac > 1.0) frac = 1.0;
        // 后端 = UPnP（261024-01 #9）：进度条跳转转交投放会话（worker 里发 AVTransport Seek REL_TIME）。
        // 时长未知（渲染器还没报）时不瞎跳，如实返回。
        const auto st = rta::net::CastManager::instance().get_state();
        if (g_upnpPlayer.load() || st.running) {
            if (st.running && rta::net::CastManager::is_airplay_dev(st.device)) {
                return "{\"ok\":false,\"error\":\"AirPlay 投放暂不支持拖动进度\",\"airplay\":true}";
            }
            if (st.running && st.durationSec > 0.0) {
                rta::net::CastManager::instance().seek_seconds(frac * st.durationSec);
                return "{\"ok\":true,\"upnp\":true}";
            }
            return "{\"ok\":true,\"upnp\":true,\"skipped\":true}";
        }
        ps.seekReq.store(frac);
        return "{\"ok\":true}";
    }

    if (rq.path.rfind("/api/pause", 0) == 0) {
        ct = "application/json; charset=utf-8";
        int on = 1;
        const size_t q = rq.path.find("?on=");
        if (q != std::string::npos) on = atoi(rq.path.c_str() + q + 4);
        // 后端 = UPnP：暂停 / 继续转交投放会话（AVTransport Pause / Play）
        const auto st = rta::net::CastManager::instance().get_state();
        if (g_upnpPlayer.load() || st.running) {
            rta::net::CastManager::instance().set_paused(on != 0);
            return std::string("{\"ok\":true,\"paused\":") + ((on != 0) ? "true" : "false") + ",\"upnp\":true}";
        }
        ps.pauseReq.store(on != 0);
        return std::string("{\"ok\":true,\"paused\":") + ((on != 0) ? "true" : "false") + "}";
    }

    if (rq.path.rfind("/api/stop", 0) == 0) {
        ct = "application/json; charset=utf-8";
        g_upnpQueueActive.store(false);
        const bool wasUpnp = g_upnpPlayer.exchange(false);
        ps.stopJoin();          // 原子停线程（stop 标志已在其中置位并复位）
        ps.pauseReq.store(false);
        ps.seekReq.store(-1.0);
        ps.paused.store(false);
        ps.playing.store(false);
        {
            std::lock_guard<std::mutex> lk(g_lastEndMx);
            g_lastEnd.isPosZeroNoErr = false;
        }
        // 投放会话若还在跑（含手动「开始投放」的会话），一并停掉 —— 底栏「停止」只能有一个结果。
        if (wasUpnp || rta::net::CastManager::instance().get_state().running)
            rta::net::CastManager::instance().stop();
        set_active_cast_dev("");
        // 停止播放后清零 bit-perfect 结论（停播后结论已无对象，不留上次播放的旧结论）
        {
            std::lock_guard<std::mutex> lk(ps.mtx);
            ps.bpState.clear();
            ps.bpWhy.clear();
            ps.bpInputsKnown = false;
            ps.rawVolumeLocked = false;
            // 停播后回退原因也失去对象：若不清，/api/status 会一直带出上一首的 fallbackWhy，
            // 用户会看到「已回退共享」的旧说明停在已停止的界面上。
            ps.outFallbackWhy.clear();
        }
        return "{\"ok\":true}";
    }

    if (rq.path.rfind("/api/status", 0) == 0) {
        ct = "application/json; charset=utf-8";
        // 261024-01 #9：后端 = UPnP 时，播放器状态唯一来源 = 投放会话（一条会话、一个数字），
        // 否则底栏与「投放实时状态」会各显示一套进度，互相打架。
        // ---- 2026-11-10：播放中三层同率实时自证（HQPlayer 环节 2 判据化）----
        // ps.bpState 是开流那一刻的静态结论；若设备采样率在播放中途被别的进程改回去，
        // HAL 会开始重采样，而旧代码毫无察觉。这里对活动 sink 每次查询重读
        // nsrt/sfmt/pft，broken 时把徽标当场降级为 no（并写具体理由）。
        // 用 g_activeSink 现成的原子指针，不新开线程、不进实时回调。
        std::string liveLayerWhy;
        {
            std::lock_guard<std::mutex> slk(g_activeSinkMtx);
            if (OutSink* s = g_activeSink.load()) {
                if (auto* ca = dynamic_cast<CoreAudioSink*>(s)) {
                    // 只对**独占**路径用三层理由覆盖：共享模式本来就因「经系统混音」
                    // 判 no（bp_verdict 的 sharedMixer 一票否决），那里若再写
                    // 「设备格式变化」会把真正原因盖掉，属误导。
                    if (!ca->shared_output_mode()) {
                        const auto lv = ca->three_layer_check();
                        if (!lv.ok) liveLayerWhy = lv.why;
                    }
                }
            }
        }
        rta::net::CastState castSt = rta::net::CastManager::instance().get_state();
        bool castMode = false;
        bool castTransition = false;
        if (castSt.running || g_upnpPlayer.load()) {
            if (castSt.running) {
                castMode = true;
                g_upnpPlayer.store(true);
            } else if (g_upnpQueueActive.load()) {
                castMode = true;
                castTransition = true;
            } else {
                // 投放自然结束（渲染器播完 / 出错被停）：播放器回到停止态并清掉投放标志
                g_upnpPlayer.store(false);
                ps.playing.store(false);
                ps.paused.store(false);
            }
        }
        // 异步失败（phase=error）时 running 已经是 false，castMode 也随之变 false；
        // 若不在这里单独记住失败原因，errStat 会退回空的 ps.error ⟹ 界面只剩一句空错误，
        // 用户根本不知道投放为什么没起来（实测：ANNOUNCE 403 时投放面板报错、底栏一片空白）。
        const bool castFailed = (castSt.phase == "error" && !castSt.error.empty());
        std::lock_guard<std::mutex> lk(ps.mtx);
        std::ostringstream j;
        const size_t pl2 = ps.played.load(), tt = ps.total.load();
        const bool isAirPlayCast = castMode && rta::net::CastManager::is_airplay_dev(castSt.device);
        const double pos = castMode ? (castTransition ? 0.0 : castSt.positionSec)
                                    : (ps.outRate > 0 ? (double)pl2 / ps.outRate : 0.0);
        double dur = castMode ? (castTransition ? 0.0 : castSt.durationSec)
                              : (ps.outRate > 0 ? (double)tt / ps.outRate : 0.0);
        if (castMode && dur <= 0.0 && ps.outRate > 0 && tt > 0) {
            dur = (double)tt / ps.outRate;
        }
        const bool isCastPlaying = (castSt.phase == "playing" || castSt.phase == "serving");
        const bool isCastPreparing = (castSt.phase == "connecting" || castSt.phase == "decoding" || castSt.phase == "discovering");
        const bool playingStat = castMode ? (isCastPlaying || isCastPreparing) : ps.playing.load();
        const bool pausedStat = castMode ? (castTransition ? false : (castSt.paused || castSt.transportState == "PAUSED" || castSt.transportState == "PAUSED_PLAYBACK")) : ps.paused.load();
        const bool rawVolLockedStat = (playingStat && !castMode && ps.rawVolumeLocked);
        const std::string curStat = castMode
            ? (castTransition ? ps.current : (!castSt.sourceFile.empty() ? castSt.sourceFile : ps.current))
            : ((castFailed && !castSt.sourceFile.empty()) ? castSt.sourceFile : ps.current);
        const std::string errStat = castMode
            ? (castTransition ? ps.error : (!castSt.error.empty() ? castSt.error : ps.error))
            : (castFailed ? castSt.error : ps.error);
        const uint32_t rateStat = castMode ? (castTransition ? 0u : castSt.sampleRate) : ps.outRate;
        const int bitsStat = castMode ? (castTransition ? 0 : castSt.bits) : ps.outBits;
        // 2026-10-24（用户 261024-04 #8）：GPU 语义拆分。组合语义的唯一事实源 =
        // rta::meta::playback_gpu_flags（src/meta/statusflags.h，带真值表与单测）：
        //   gpu         = GPU 可用性（与本次播放无关，旧字段名保留）
        //   gpuUsed     = 本次播放 GPU 真的参与了计算（升频 或 卷积）
        //   gpuResample / gpuConv = 两条路径各自的实测结果
        // 投放模式下卷积仍在远端无参与（convGpu=false），但 UPnP 本机升频可显式走 Metal，
        // 故 resampleGpu 如实取本次投放会话的实测结果（避免拿上一首本地播放残留冒充）。
        rta::meta::PlaybackGpuInput gpuIn;
        gpuIn.gpuAvailable = rta::dsp::GpuBridge::instance().available();
        gpuIn.resampleGpu  = castMode ? (!castTransition && castSt.gpuResample) : ps.gpu;
        gpuIn.convGpu      = castMode ? false : ps.gpuConvUsed.load();
        const rta::meta::PlaybackGpuFlags gpuF = rta::meta::playback_gpu_flags(gpuIn);
        const ProcMemInfo memNow = proc_mem();   // 内存遥测（大文件卡死判据：峰值内存）
        j << "{\"ok\":true";
        if (!castMode && playingStat) {
            std::lock_guard loopLock(g_trackLoop.mutex);
            if (!g_trackLoop.id.empty()) {
                j << ",\"loopSession\":\"" << g_trackLoop.id << "\""
                  << ",\"loopCueStart\":" << g_trackLoop.cueStart
                  << ",\"loopCueEnd\":" << g_trackLoop.cueEnd;
            }
        }
        j << ",\"wsMb\":" << memNow.wsMb
          << ",\"wsPeakMb\":" << memNow.peakMb
          << ",\"playing\":" << (playingStat ? "true" : "false")
          << ",\"current\":\"" << jesc(curStat) << "\""
          << ",\"error\":\"" << jesc(errStat) << "\""
          << ",\"info\":\"" << jesc(ps.info) << "\""
          << ",\"paused\":" << (pausedStat ? "true" : "false")
          << ",\"rawVolumeLocked\":" << (rawVolLockedStat ? "true" : "false")
          << ",\"volumeWritable\":" << (rawVolLockedStat ? "false" : "true")
          << ",\"pos\":" << pos
          << ",\"dur\":" << dur
          << ",\"outRate\":" << rateStat
          // 升频/降采样判定必须有后端证据（源速率 vs 输出速率），不能靠传输类型猜。
          // 2026-11-09（用户截图：48000→44100 被标成「GPU 升频」）：本地播放这条路
          // 以前恒给 0/false ⟹ 前端拿不到两端数字，只能对 why 文案做"含「重采样」"的
          // 子串匹配来猜方向，于是降采样被当成升频。现在本地也给真值（ps.inRate/outRate）。
          << ",\"inRate\":" << (castMode ? (castTransition ? 0u : castSt.sourceRate) : ps.inRate)
          << ",\"resampled\":" << (castMode ? ((!castTransition && castSt.resampled) ? "true" : "false")
                                             : ((ps.inRate > 0 && rateStat > 0 && (uint32_t)rateStat != ps.inRate) ? "true" : "false"))
          << ",\"twoStage\":" << ((!castMode && ps.resampleTwoStage) ? "true" : "false")
          << ",\"taps\":" << (castMode ? 0ULL : (unsigned long long)ps.resampleActualTaps)
          << ",\"nominalTaps\":" << (castMode ? 0 : ps.resampleNominalTaps)
          << ",\"tapsPerPhase\":" << (castMode ? 0 : ps.resampleTapsPerPhase)
          << ",\"tapsPerInput\":" << (castMode ? 0 : ps.resampleTapsPerInput)
          << ",\"stage1Taps\":" << (castMode ? 0 : ps.resampleStage1Taps)
          << ",\"stage2Taps\":" << (castMode ? 0 : ps.resampleStage2Taps)
          << ",\"actualTaps\":" << (castMode ? 0ULL : (unsigned long long)ps.resampleActualTaps)
          << ",\"upsampleApplied\":" << ((castMode && !castTransition && castSt.upsampleApplied) ? "true" : "false")
          << ",\"upsampleForced\":" << ((castMode && !castTransition && castSt.upsampleForced) ? "true" : "false")
          << ",\"servedRate\":" << (castMode ? (castTransition ? 0u : castSt.servedRate) : 0u)
          << ",\"servedFilter\":\"" << jesc(castMode ? castSt.servedFilter : std::string()) << "\""
          << ",\"servedBits\":" << (castMode ? (castTransition ? 0 : castSt.servedBits) : 0)
          << ",\"upsampleNote\":\"" << jesc(castMode ? (castTransition ? "" : castSt.upsampleNote) : "") << "\""
          << ",\"prepPercent\":" << (castMode ? (castTransition ? -1 : castSt.prepPercent) : -1)
          << ",\"prepFramesDone\":" << (castMode ? (castTransition ? 0ULL : castSt.prepFramesDone) : 0ULL)
          << ",\"prepFramesTotal\":" << (castMode ? (castTransition ? 0ULL : castSt.prepFramesTotal) : 0ULL);
        {
            const auto castUpDec = current_cast_upsample_from_conf();
            const bool castForceEff = castUpDec.applyUpsample && (conf_get("cast_upsample_force", "0") == "1");
            j << ",\"castUpsample\":" << (castUpDec.applyUpsample ? "true" : "false")
              << ",\"castUpsampleFollowsPlayback\":true"
              << ",\"castUpsampleForce\":" << (castForceEff ? "true" : "false")
              << ",\"castCeiling\":" << get_cast_upsample_ceiling();
        }
        j << ",\"outBits\":" << bitsStat
          << ",\"gpu\":" << (gpuF.gpu ? "true" : "false")
          << ",\"gpuUsed\":" << (gpuF.gpuUsed ? "true" : "false")
          << ",\"gpuResample\":" << (gpuF.gpuResample ? "true" : "false")
          << ",\"gpuConv\":" << (gpuF.gpuConv ? "true" : "false")
          << ",\"rg\":\"" << jesc(ps.rgMode) << "\""
          << ",\"rgDb\":" << ps.rgAppliedDb
          << ",\"rgClip\":" << (ps.rgClipLimited ? "true" : "false")
          << ",\"rgSource\":\"" << jesc(ps.rgSource) << "\""
          << ",\"rgNote\":\"" << jesc(ps.rgNote) << "\""
          << ",\"volDb\":" << ps.volDb.load()
          << ",\"startDb\":" << ps.startDb.load()
          << ",\"pad\":" << ps.dbgPad.load() << ",\"skips\":" << ps.dbgSkips.load()
          << ",\"w0\":" << g_dbgW0.load() << ",\"wr\":" << g_dbgWr.load()
          << ",\"peak\":" << g_dbgPeak.load() << ",\"clip\":" << g_dbgClip.load()
          << ",\"wf\":" << g_dbgWf.load() << ",\"pulls\":" << g_dbgPulls.load()
          << ",\"per\":" << g_dbgPer.load()
          // C2 遥测（2026-10-24 N300 欠载）：dry=设备缓冲空且我们写不进去的次数（≈可闻「啵」），
          // dryms=累计毫秒，ev/evint=事件次数/间隔中位数，prod=pull_chunk 最长阻塞毫秒。
          // 2026-10-26（用户实测：预设卡「当前设备」不跟随实际播放设备）：
          //   前端需要知道当前输出设备，才能在换设备后刷新 /api/preset/caps。
          //   /api/status 之前没有这个字段 ⟹ 卡片一直显示上次探测的结果。
          //   设备 id 的真相源是配置文件（conf_get("device")，空 = 默认设备），
          //   与 /api/preset/caps 探测用的是同一个来源（见上方 preset_caps 实现）。
          << ",\"device\":\"" << jesc(conf_get("device", "")) << "\""
          << ",\"dry\":" << g_dbgDry.load()
          << ",\"dryms\":" << g_dbgDryMs.load()
          << ",\"ev\":" << g_dbgEv.load()
          << ",\"evint\":" << g_dbgEvInt.load()
          << ",\"prod\":" << g_dbgProd.load()
          << ",\"decodeMs\":" << ps.decodeMs.load()
          << ",\"ffmpegMs\":" << ps.ffmpegMs.load()
          << ",\"wavReadMs\":" << ps.wavReadMs.load()
          << ",\"dspChunkUs\":" << ps.dspChunkUs.load()
          << ",\"dspBlockMs\":" << (ps.dspChunks.load() > 0 ? (double)ps.dspTotalUs.load() / (ps.dspChunks.load() * 1000.0) : 0.0)
          << ",\"dspTotalMs\":" << ((double)ps.dspTotalUs.load() / 1000.0)
          << ",\"scanMs\":" << Library::instance().lastScanMs()
          // 2026-10-23（用户 261023-02 #1）：status 也带上 bit-perfect 结论，
          // 让底栏徽标不用额外请求 /api/signal 就能显示（轮询已经是 400ms 一次）。
          // 2026-11-10：播放中三层被改回去 ⟹ 当场降级（覆盖开流时的静态结论）
          << ",\"bitPerfect\":\"" << jesc(castMode ? "no" : (liveLayerWhy.empty() ? ps.bpState : std::string("no"))) << "\""
          << ",\"bitPerfectWhy\":\"" << jesc(castMode ? (isAirPlayCast ? "AirPlay 投放：44100 Hz / 16 bit ALAC，端到端逐位未获验证" : "UPnP 投放：源文件按原采样率供源，本机不做升频；接收端是否重采样由对方决定（本机 DSP 未介入）") : (liveLayerWhy.empty() ? ps.bpWhy : ("播放中设备格式变化：" + liveLayerWhy))) << "\""
          // U5（v3.3.11）：本次 PCM 采样率族策略与是否跨族（投放模式无本地 PCM 决策 ⟹ 空/false）。
          << ",\"rateFamilyPolicy\":\"" << jesc(castMode ? std::string() : ps.rateFamilyPolicy) << "\""
          << ",\"rateCrossFamily\":" << ((!castMode && ps.rateCrossFamily) ? "true" : "false")
          // ---- 输出格式自证（2026-10-26 F-5，mac 口径）----
          // 为什么底栏只拿到 outRate 会误判：DoP 的 outRate 是**载波率**
          // （DSD128/48k 族 = 6144000/16 = 384000），和"PCM 升频到 384k"数字完全一样。
          // 所以这里必须同时给 dsdRate（1-bit 有效码率）与 carrierRate（PCM 载波率），
          // 三个数一起才自证得清"到底是真 DSD 还是 PCM 降级"。
          //   outMode      coreaudio | shared | null | upnp | ""（未播过）
          //                ★ 绝不出现 wasapi/asio/native：mac 无 ASIO、无 Native DSD 通路
          //   dsd          实际 DSD 档位（64/128/256/512；PCM = 0）
          //   dsdRate      1-bit 有效码率（DSD128 = 6144000；PCM = 0）
          //   carrierRate  DoP 的 PCM 载波率 = dsdRate/16（DSD128 = 384000；PCM = 0）
          //   modFamily    调制器族（PCM / DirectSDM 直通 = 空）
          //   modOrder     **实际生效**阶数（降阶保护后的值，不是用户填的值）
          //   fallbackWhy  非空 = 与用户请求不一致的中文原因（空 = 没降级）
          << ",\"outMode\":\"" << jesc(castMode ? (isAirPlayCast ? "airplay" : "upnp") : ps.outMode) << "\""
          << ",\"hogRequested\":" << (castMode ? "false" : (ps.hogRequested.load() ? "true" : "false"))
          << ",\"hogAcquired\":" << (castMode ? "false" : (ps.hogAcquired.load() ? "true" : "false"))
          << ",\"dsd\":" << ps.outDsdLevel
          << ",\"dsdRate\":" << ps.outDsdRate
          << ",\"carrierRate\":" << ps.outCarrierRate
          << ",\"modFamily\":\"" << jesc(ps.outModFamily) << "\""
          << ",\"modOrder\":" << ps.outModOrder
          << ",\"fallbackWhy\":\"" << jesc(castMode ? (isAirPlayCast ? "AirPlay 投放：44100 Hz / 16 bit ALAC 网络推流（非 bit-perfect）" : "UPnP 投放：输出格式与采样率由远端渲染器决定（本机 DSP 未介入，无法自证）") : ps.outFallbackWhy) << "\""
          << ",\"transport\":\"" << jesc(castMode ? (isAirPlayCast ? "airplay" : "upnp") : ps.outTransport) << "\""
          << ",\"sharedOnly\":" << (castMode ? "true" : (ps.outSharedOnly ? "true" : "false"))
          << ",\"latencyKnown\":" << (castMode ? (castSt.latencyKnown ? "true" : "false") : (ps.outLatencyKnown ? "true" : "false"))
          << ",\"latencyMs\":" << (castMode ? castSt.latencyMs : ps.outLatencyMs)
          << ",\"latencySource\":\"" << jesc(castMode ? castSt.latencySource : ps.outLatencySource) << "\""
          << ",\"castMode\":" << (castMode ? "true" : "false")
          << ",\"castPhase\":\"" << jesc(castMode ? castSt.phase : "") << "\""
          << ",\"castDevice\":\"" << jesc(castMode ? castSt.device : "") << "\""
          << ",\"transportState\":\"" << jesc(castMode ? castSt.transportState : "") << "\""
          << ",\"upnpVolumeSupported\":" << (castMode ? (castSt.volumeSupported ? "true" : "false") : "false")
          << ",\"upnpVolume\":" << (castMode ? castSt.currentVolume : -1)
          << ",\"castVolumeSupported\":" << (castMode ? (castSt.volumeSupported ? "true" : "false") : "false")
          << ",\"castVolume\":" << (castMode ? castSt.currentVolume : -1);
        const MetaSettings msStat = meta_settings_load();
        bool hasKeyStat = false;
        {
            const rta::meta::LlmConfig cfg = rta::meta::llm_config_load(llm_conf_path());   // exe 同目录，不随 cwd 漂移
            hasKeyStat = !cfg.apiKey.empty();
        }
        j << ",\"hasLlmKey\":" << (hasKeyStat ? "true" : "false")
          << ",\"summaryEnabled\":" << (msStat.summary ? "true" : "false")
          << "}";
        return j.str();
    }

    // 2026-10-25（task-12）：/api/asio 与 /api/asiodevices 已整段删除（不是返回空列表）。
    // 理由：后端没了还留着"永远返回空驱动清单"的假路由，只会让前端继续以为"本机没装驱动"，
    // 那是会误导用户去装一个 macOS 上根本不需要的东西的假结论。现在它落到这里 = 明确的 not found。
    ct = "application/json; charset=utf-8";
    return "{\"ok\":false,\"error\":\"not found\"}";
}

// ---------------- 页面 ----------------
static std::string page() {
    std::string h = rta::net::rta_ui_page();
    std::string fo, so;
    // 滤波器下拉：文案里标出预设自带相位（用户 2026-10-22 功能2 要把"预设"讲明白）。
    // 设置页的 #sp_phasemsg 也从这份数据取真实值（/api/filters），不靠前端硬编码。
    for (const auto& fp : rta::dsp::filter_presets()) {
        fo += "<option value=\"" + std::string(fp.name) + "\">" + fp.name
            + (fp.twoStage ? "  [两段式]" : "")
            + (fp.phase == rta::dsp::PhaseKind::Minimum ? "  [最小相位]"
             : fp.phase == rta::dsp::PhaseKind::Intermediate ? "  [混合相位]"
             : "  [线性相位]")
            + "</option>";
    }
    for (const char* s : {"auto", "none", "NS1", "NS4", "NS5", "NS9", "LNS15", "RPDF", "TPDF", "Gauss1", "Shaped"}) {
        so += std::string("<option value=\"") + s + "\">" + s + "</option>";
    }
    // 占位符要【全部】替换：FILTER_OPTS 同时被 1x 和 Nx 两个下拉使用，
    // 之前只 replace 第一处，Nx 那个下拉于是留着字面量、一个选项都没有，
    // 也就是"Nx 滤波器"根本选不了（本轮修）。
    auto fill_all = [&h](const std::string& key, const std::string& val) {
        if (val.empty()) return;
        for (size_t p = h.find(key); p != std::string::npos; p = h.find(key, p + val.size()))
            h.replace(p, key.size(), val);
    };
    fill_all("FILTER_OPTS", fo);
    fill_all("SHAPER_OPTS", so);
    return h;
}

// ===========================================================================
// 单进程合并（2026-10-25）：CLI 与进程内 embedded 共用同一份初始化 / 收尾。
//
// 为什么抽出来而不是复制：初始化顺序有强约束（库索引 → 源配置 → 代理 → MetaStore →
// OPRA → PEQ → 设置 → 空库首扫），收尾顺序也有强约束（先停控制面 → 停播放 → 停采集 →
// 收预解码 → 停扫描 → 等后台任务）。任何一处顺序错了都是 SIGABRT 或悬垂线程。
// 两条形态只允许在「有没有 HTTP 监听」和「要不要开浏览器」这两点上不同。
// ===========================================================================

// ---- 后台 detached 任务追踪：g_bgJobs/g_bgCv 的声明已上移到文件前部（g_httpListening 附近）----
// 返回 true = 全部收完；false = 超出预算（调用方必须如实记录，不许假装收干净了）
static bool bg_jobs_wait(std::chrono::milliseconds budget) {
    std::unique_lock<std::mutex> lk(g_bgMx);
    return g_bgCv.wait_for(lk, budget, [] { return g_bgJobs.load() == 0; });
}

// ---- 启动横幅（1.0.5 可观测性）----
// 版本/构建时间/PID/端口/OS/CPU/GPU/端点数/内测标识 —— 现场排查第一眼就有的信息。
static void core_log_startup_banner(unsigned port, bool embedded) {
    std::ostringstream b;
    b << "STARTUP v" << RLPLAYER_VERSION
      << " build=" << g_buildTime
      << " pid=" << current_pid()
      << " port=" << port
      << " os=" << rta::diag::os_version_string()
      << " cpu=" << rta::diag::cpu_brand()
      << " gpu=" << (rta::dsp::GpuBridge::instance().available() ? "available" : "unavailable")
      << "(" << rta::dsp::GpuBridge::instance().status() << ")"
      << " endpoints=" << (
          [] { size_t n = 0; for (const auto& d : mac_enum_devices()) if (d.hasOutput) ++n; return n; }()
      );
    const std::string tester = rta::diag::read_tester();
    if (!tester.empty()) b << " tester=" << tester;
    // embedded 明确标注：这个进程没有本地 HTTP 端口（port=0 会被误读成"随机端口"）
    if (embedded) b << " mode=embedded";
    play_log(b.str());
    printf("%s\n", b.str().c_str());
}

// ---- 共享初始化（不含 HTTP 监听、不含开浏览器）----
static void core_init_common() {
    // 2026-10-28 用户实测「点目录里不存在的曲目 → 窗口直接消失」的根因修复（SIGPIPE）。
    // 现场证据：launchd 日志 `exited due to SIGPIPE | sent by RLPlayer[pid]`；runningboardd
    // 报 `termination reported by launchd (2, 13, 13)`；**没有** .ips 崩溃报告、**没有**
    // SHUTDOWN 日志 —— 进程是被信号直接打死的，写已关闭的管道即触发。
    // 为什么 .app 必现、CLI 不复现：.app 由 launchd 启动，stdout/stderr 没有终端承接；
    // 一旦读端关闭，任何 printf/fprintf 写下去就是 SIGPIPE，默认动作=终止进程。
    // 修法：忽略 SIGPIPE（服务端/长期进程的标准做法）⟹ 写失败退化成 EPIPE 返回错误，
    // 由调用方判断；进程不再因为这个原因猝死。此处对 .app 与 CLI 两条启动路径同时生效。
    ::signal(SIGPIPE, SIG_IGN);
    rta::crash::install();    // 崩溃转储（1.0.5）：dump 落 exe 目录 dumps\，filter 先写日志
    setvbuf(stdout, nullptr, _IONBF, 0);
    // 系统级调优：提高进程优先级 + 把系统定时器精度提到 1ms。
    // 默认 15.6ms 的定时器粒度会让喂数节奏变粗（Round 6 实测过这个问题）。
    // macOS：无 timeBeginPeriod 等价物（AUHAL 回调按设备时钟拉数据，不依赖 host 定时器精度）。
    // 喂数线程走高 QoS；进程级 renice 需要 root，不做（如实记录，不假装等效）。
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);

    // 2026-10-25（默认目录纠正配套）：**必须**在任何 load() 之前搬旧数据。
    // 顺序敏感：queue_load / Library::load / SourceManager::load 都从 path_in_exe_dir()
    // （= 新的 config_dir）读，先搬后读才不会让老用户"设置和曲库全没了"。
    migrate_legacy_state_files();
    rta::diag::DiagConfig diagConfig;
    diagConfig.dir = pathToUtf8(fs::path(path_in_exe_dir("rlplayer-events.jsonl")).parent_path());
    diagConfig.app_version = RLPLAYER_VERSION;
    g_diagStartup = rta::diag::diag_start(diagConfig);
    // 失败码由 diag_start 给出（event_log / run_marker / dir_lock 三种），不再在调用点硬编码。
    if(!g_diagStartup.ok) std::fprintf(stderr,"DIAG_START_FAILED code=%s reason=%s\n",
        g_diagStartup.code.empty()?"diag.event_log_unwritable":g_diagStartup.code.c_str(),
        rta::diag::redact_text(g_diagStartup.error).c_str());
    if(g_diagStartup.secondary) std::fprintf(stderr,"DIAG_SECONDARY sid=%s dir=%s\n",
        g_diagStartup.sid.c_str(), g_diagStartup.dir.c_str());
    rta::diag::EventLogConfig uiConfig;
    // 事件目录用**实际**目录：副实例在 instances/<sid>/，不能跟着主实例写同一个 uievents.jsonl。
    uiConfig.dir = g_diagStartup.dir.empty()?diagConfig.dir:g_diagStartup.dir; uiConfig.file = "uievents.jsonl";
    diag_ui_log().set_config(uiConfig);
    diag_ui_log().set_sid(diag_sid());
    diag_ui_log().open();

    queue_load();                             // 恢复上次的播放列表
    Library::instance().setScanLogHook([](const std::string& message) {
        play_log("LIBSCAN " + message); // 扫描完成/未落指纹/定点重试原因统一归入 LIBSCAN。
    });
    Library::instance().load();               // 载入音乐库索引
    (void)Library::instance().albumCount();   // 整理并缓存初始专辑数（让 snapshot 的 albumCountFast 有初值）
    // 2026-10-24（用户 261024-01 #5）：流媒体服务器配置必须开机载入。
    // 旧版从未调用过 SourceManager::load() —— 填过的服务器重启后就"消失"，只能重填。
    SourceManager::instance().load(path_in_exe_dir("rlplayer-sources.conf"));
    // 可选后备代理(P1.5):rlplayer-llm.conf 里 proxy=http://127.0.0.1:7897(可省)。
    // 非空则本进程全部 http_get/http_post 走它(HTTPS 由 WinHTTP 走 CONNECT 隧道);
    // 没有该行 = 直连,现状行为不变(本机 MusicBrainz 已可直连,代理只是后备)。
    {
        const std::string proxy = llm_conf_proxy_line();
        if (!proxy.empty()) {
            rta::net::set_http_proxy(proxy);
            printf("HTTP 代理: %s(来自 rlplayer-llm.conf 的 proxy= 行)\n", proxy.c_str());
        }
    }
    // MetaBase 存放 exe 同目录 rlplayer-meta/(与播放日志/设置同位置约定);
    // 播放触发补全与 /api/enrich、/api/meta、/api/cover、/api/lyrics 都走这个单例
    //
    // 2026-10-23 真机 DEBUG(用户反馈「升级后封面/歌词没了」):
    //   旧版把 metabase 落在**进程工作目录**,新版固定在 exe 目录 → 老用户既有的歌词/内嵌封面缓存
    //   全部"看不见"(数据没丢,只是指到了另一个空目录)。这里做**一次性只读回退**:
    //   exe 目录下没有 metabase、而工作目录下有 → 继续用工作目录那份,老用户无感;
    //   exe 目录下已经有 → 用 exe 目录(新数据写新位置,不会两边分裂)。
    {
        std::string metaBase = path_in_exe_dir("rlplayer-meta");
        std::error_code mec;
        if (!fs::is_directory(fs::u8path(metaBase), mec)) {
            const fs::path legacy = fs::u8path("rlplayer-meta");
            if (fs::is_directory(legacy, mec)) {
                metaBase = pathToUtf8(fs::absolute(legacy, mec));
                play_log("METABASE legacy(工作目录): " + metaBase);
            }
        }
        rta::meta::MetaStore::instance().setBaseDir(metaBase);
        rta::meta::EntityStore::instance().setBaseDir(metaBase);
    }
    rta::dsp::OpraService::instance().init(rta::platform::module_dir_utf8() + "/data/opra_index.json", rta::platform::module_dir_utf8());
    // 20 段参数均衡 PEQ（261024-02 #6）：开机载入用户当前设置；文件不存在 = Flat（20 段 0dB）
    peq_load_current();
    // 1.1.1.4：启动时是否补一次后台增量扫描（默认开；rlplayer-settings.conf 里 scanonstartup=0 关闭）
    bool scanOnStartup = true;
    {
        std::ifstream f(path_in_exe_dir("rlplayer-settings.conf"));
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t e = line.find('=');
            if (e == std::string::npos) continue;
            const std::string k = line.substr(0, e);
            const std::string v = line.substr(e + 1);
            if (k == "scanThreads" || k == "scanthreads") {
                const int st = atoi(v.c_str());
                if (st > 0) Library::instance().setScanThreads((size_t)st);
            }
            if (k == "streamdecode") {
                rta::audio::set_stream_decode_enabled(v != "0" && v != "false");
            }
            if (k == "gpuvendor") {
                rta::dsp::set_gpu_vendor(rta::dsp::normalize_gpu_vendor(v));
                rta::dsp::GpuBridge::instance().reload();
            }
            if (k == "scanonstartup" || k == "scanOnStartup") {
                scanOnStartup = !(v == "0" || v == "false" || v == "False" || v == "FALSE");
            }
        }
    }
    if (Library::instance().trackCount() == 0) {
        printf("音乐库为空，开始首次扫描（根目录见 rlplayer-library.conf）…\n");
        play_log("LIBSCAN startup scan reason=empty");
        Library::instance().startScan();
    } else if (scanOnStartup) {
        // 后台只遍历目录并比较持久指纹，不因索引年龄触发整库扫描。
        Library::instance().startStartupScan([](const std::string& reason, bool willScan) {
            play_log(std::string("LIBSCAN startup ") + (willScan ? "scan" : "skip") + " reason=" + reason);
        });
    } else {
        play_log("LIBSCAN startup skip reason=disabled");
    }
}

// ---- 共享收尾（调用方必须已经停掉「新请求入口」）----
// 顺序不能动：播放线程可能还在 prefetch/写 ps，采集线程可能还在摸 CoreAudio，
// 扫描线程持有 Library 的 th_（joinable 的析构 = terminate → mac .app 实测 SIGABRT）。
static void core_shutdown_common() {
    // 退出观测（2026-10-27 B-8）：这行原来只在 cli_main() 里打，而 .app 走的是
    // stop_embedded() → 本函数，**绕过了它** ⟹ 用户在 .app 里遇到「关闭卡顿」时
    // 日志里什么都没留下（这正是这个问题一直没被定位到的原因之一）。移到这里，
    // 两条路径（CLI / embedded）都有同一份观测。
    {
        std::ostringstream o;
        o << "SHUTDOWN joinable: player=" << (g_ps.th.joinable() ? 1 : 0)
          << " prefetch=" << (g_pre.th.joinable() ? 1 : 0)
          << " scan=" << (g_wb.th.joinable() ? 1 : 0);
        play_log(o.str());
    }
    g_upnpQueueActive.store(false);
    g_upnpPlayer.store(false);
    g_ps.stopJoin();        // 原子停播放线程（协作：置 stop 让 queue_thread / upnp_queue_thread 自己退）
    rta::net::CastManager::instance().stop();
    g_inputSession.stop();  // 停采集（同样协作）
    // 预解码槽：只在播放线程停掉之后才安全 join（queue_thread 是唯一会起它的地方）
    if (g_pre.th.joinable()) g_pre.th.join();
    // 库扫描线程必须在 exit() 的静态析构前收掉（th_ joinable 的析构 = terminate；
    // mac .app 实测 SIGABRT，2026-10-25）。Library 析构里还有兜底，这里保证顺序。
    Library::instance().stopScan();
    Library::instance().joinScan();
    // 写回批任务：**不可取消**（writeback_library 没有 cancel 钩子），只能等它跑完。
    // 绝不 detach —— 它全程摸 MetaStore 单例，detach 之后壳进程继续活着 = 悬垂访问。
    {
        std::thread prev;
        {
            std::lock_guard<std::mutex> lk(g_wb.mtx);
            if (g_wb.th.joinable()) prev = std::move(g_wb.th);
        }
        if (prev.joinable()) prev.join();
    }
    // detached 的后台任务（元数据补全 / 资料整理）：
    // 取消网络后等待确认归零；若超过诊断预算仅记日志，继续等待直到真正归零，
    // 绝不在还有 detached 任务读 MetaStore / 锁时返回去析构单例（防止 UAF）。
    const auto tWait0 = std::chrono::steady_clock::now();
    bool budgetWarned = false;
    // ⚠️ 2026-10-28 用户实测「退出太慢、还会卡死」的根治点：
    //   之前这里是**无限等**（宁可挂住也不提前返回）。挂住的原因很现实：某些后台任务
    //   卡在不可取消的阻塞调用里（出站连接、ffmpeg、文件系统），永远等不到归零 ⟹ 进程
    //   再也退不出去，用户看到的就是「点完叉没反应 / 卡死」。
    //   现在：给等待一个**硬上限**；超时后用 _exit(0) 直接结束进程：
    //     * _exit 不跑静态析构 ⟹ 不存在“返回后析构、而线程还在访问单例”的 UAF 风险；
    //     * 又不像 force-kill 那样粗暴（这是进程自己决定退出，退出码 0）；
    //     * 用户侧表现为「最多卡 kBgWaitHardCapMs，然后一定退掉」，而不是永远挂住。
    static constexpr long long kBgWaitHardCapMs = 2500;
    bool hardCapHit = false;
    while (g_bgJobs.load() > 0) {
        if (!bg_jobs_wait(std::chrono::milliseconds(200))) {
            const auto tWaitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - tWait0).count();
            if (!budgetWarned && tWaitMs >= 1200) {
                budgetWarned = true;
                const int left = g_bgJobs.load();
                play_log("SHUTDOWN 后台任务超过诊断预算 1.2s（剩余 " + std::to_string(left) +
                         " 个未归零，已等待 " + std::to_string(tWaitMs) + "ms），继续等待归零以防 UAF");
                printf("!! 退出时后台任务超过 1.2s 预算仍有 %d 个未收完（已等待 %lldms，继续等待到硬上限）\n",
                       left, (long long)tWaitMs);
            }
            if (tWaitMs >= kBgWaitHardCapMs) { hardCapHit = true; break; }
        }
    }
    if (hardCapHit) {
        const int left = g_bgJobs.load();
        std::ostringstream o;
        o << "SHUTDOWN 达到硬上限 " << kBgWaitHardCapMs << "ms，仍有 " << left
          << " 个后台任务未归零 ⟹ 走 _exit(0) 直接结束（不跑静态析构，避免与在途线程竞争）";
        play_log(o.str());
        printf("!! %s\n", o.str().c_str());
        std::fflush(stdout);
        std::fflush(stderr);
        rta::diag::run_marker().abandon("shutdown_timeout");
        std::_Exit(0);      // 不跑 atexit / 静态析构；这是「保证能退」的最后一道闸
    }
    const auto tWaitTotalMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - tWait0).count();
    // 结构化指标：bg=0 inflight=0 等待时间（只有真正归零才汇报成功）
    std::ostringstream sMetric;
    sMetric << "SHUTDOWN bg=" << g_bgJobs.load()
            << " inflight=" << g_inFlight.load()
            << " waitMs=" << tWaitTotalMs;
    play_log(sMetric.str());
    play_log("SHUTDOWN 后台任务已全部收完（等待 " + std::to_string(tWaitTotalMs) + "ms）");
    diag_ui_log().close();
    rta::diag::diag_stop("user_quit");
}

// ===========================================================================
// rlapp —— 进程内 embedded 接口（给 tools/mac_host.mm 用；契约见 rlapp_core.h）
// ===========================================================================

bool rlapp::start_embedded() {
    static std::once_flag once;
    std::call_once(once, [] {
        // 单进程形态：**不** bind/listen 任何本地端口，**不** fork/open 浏览器。
        // RLPLAYER_PORT 仍固定 "8899" —— Library::confLeaf 据此走「默认实例」分支，
        // 沿用用户既有的 rlplayer-library.conf / rlplayer-index.tsv 文件名，
        // 绝不因为改造而让用户的曲库"变空"（那是 1.3.x 已经踩过一次的事故）。
        ::setenv("RLPLAYER_PORT", "8899", 1);
        // g_uiPort = 0：/api/net 与 /api/diagzip 里的 port 字段不再冒充一个真实端口。
        // 真正的"有没有在监听"由 g_httpListening 单独表达（embedded 恒 false）。
        g_uiPort = 0;
        g_lanOn = false;
        g_httpListening.store(false);
        core_init_common();
        core_log_startup_banner(0, /*embedded=*/true);
        play_log("MODE embedded（进程内直连，无本地 HTTP 监听，无浏览器 fork）");
    });
    return true;
}

// 每个请求的统一入口：分配 rid → 计时 → 记录动作 → 拦截异常并**保留原因**（D3，2026-10-29）。
// 修前（10518 附近）catch(...) 只写一句 "DISPATCH 异常已拦截"，异常类型/文本/请求全丢，
// 用户看到的是 "internal error"，我们拿到诊断包也查不出是什么炸了。
// 现在：std::exception 带 what()；未知异常也如实写 "未知异常（非 std::exception）"；
// 文本先脱敏（密钥/家目录/URL query）再写日志与返回，绝不落明文。
static std::string handle_traced(const rta::net::HttpRequest& request, std::string& contentType) {
    const std::string rid = rid_new();
    RidScope ridScope(rid);
    rta::diag::ScopedRid diagRid(rid);
    const std::string route=path_no_query(request.path);
    rta::diag::Stage stage=rta::diag::Stage::Unknown;
    if(route.rfind("/api/llm",0)==0) stage=rta::diag::Stage::Llm;
    else if(route.rfind("/api/cast",0)==0 || route.rfind("/api/upnp",0)==0) stage=rta::diag::Stage::Upnp;
    else if(route.rfind("/api/entity",0)==0 || route.rfind("/api/enrich",0)==0) stage=rta::diag::Stage::Meta;
    rta::net::HttpDiagScope httpDiag(stage);
    rta::diag::diag_beat();
    rta::net::webui_set_status(200);   // embedded 路径不会自动复位状态槽，这里显式复位
    const auto t0 = std::chrono::steady_clock::now();
    ActionRec act;
    act.ts = rlp_epoch_ms();
    act.rid = rid;
    act.method = request.method;
    act.path = path_no_query(request.path);

    std::string out;
    try {
        out = handle(request, contentType);
        act.ok = (out.rfind("{\"ok\":false", 0) != 0);
    } catch (const std::exception& e) {
        contentType = "application/json; charset=utf-8";
        const std::string why = err_text_redacted(std::string("异常原因=") + e.what());
        play_log("DISPATCH 异常已拦截 rid=" + rid + " method=" + request.method +
                 " path=" + act.path + " " + why);
        act.ok = false;
        act.dispatchException = true;
        rta::net::webui_set_status(500);
        out = "{\"ok\":false,\"usable\":false,\"code\":\"ui.internal_error\",\"rid\":\"" +
              jesc(rid) + "\",\"method\":\"" + jesc(request.method) + "\",\"path\":\"" +
              jesc(act.path) + "\",\"error\":\"" + jesc(why) + "\"}";
    } catch (...) {
        contentType = "application/json; charset=utf-8";
        play_log("DISPATCH 异常已拦截 rid=" + rid + " method=" + request.method +
                 " path=" + act.path + " 未知异常（非 std::exception）");
        act.ok = false;
        act.dispatchException = true;
        rta::net::webui_set_status(500);
        out = "{\"ok\":false,\"usable\":false,\"code\":\"ui.internal_error\",\"rid\":\"" +
              jesc(rid) + "\",\"method\":\"" + jesc(request.method) + "\",\"path\":\"" +
              jesc(act.path) + "\",\"error\":\"未知异常（非 std::exception，已拦截并记录）\"}";
    }
    act.status = rta::net::webui_status_slot()->load();
    act.ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - t0).count();
    action_record(act);
    if (act.path.rfind("/api/", 0) == 0 && act.path != "/api/ui/events" &&
        act.path != "/api/diag/channels") {
        rta::diag::Event e;
        e.evt = "request.end"; e.set_stage(rta::diag::Stage::Ui); e.rid = rid;
        e.str("path", act.path).str("method", act.method).num("status", act.status).num("elapsed_ms", act.ms).boolean("ok", act.ok);
        const auto json = contentType.find("application/json") != std::string::npos ? rta::net::json_parse(out) : rta::net::Json{};
        if (json.has("code")) e.set_code(rta::diag::find_code(json["code"].s()));
        if (act.dispatchException) e.set_code(rta::diag::find_code("ui.internal_error"));
        rta::diag::diag_emit(e);
    }
    if (contentType.find("application/json") != std::string::npos && !out.empty() && out.front() == '{' &&
        !rta::net::json_parse(out).has("rid"))
        out.insert(1, "\"rid\":\"" + jesc(rid) + "\",");
    return out;
}

std::string rlapp::dispatch(const rta::net::HttpRequest& request, std::string& contentType) {
    // 与旧 WebUi::handle 逐字一致的默认值：handler 自己改 ct（图片/JS/HTML/文本/zip）。
    contentType = "application/json; charset=utf-8";
    rta::net::webui_status_slot()->store(200); // 工作线程复用时不继承上一请求状态。
    // 这里【绝不】加全局请求锁：WKURLSchemeHandler 用多个工作线程并发回调，
    // 加锁就把旧 WebUi「每连接一个工作线程」的并行能力退化回串行（那是本轮明确禁止的）。
    // 线程安全由 handle() 内部原有的 per-endpoint 锁（ps.mtx / g_q.mtx / g_logMx …）保证，
    // 与旧路径完全相同 —— 旧路径本来就是在任意工作线程上跑同一个 handle()。
    //
    // 并发观测（无锁）：进入 +1，更新峰值，离开 -1。全是 relaxed 原子操作，不进临界区，
    // 因此这个探针本身不会成为「隐形的串行化」——否则它就是在测自己。
    struct InFlight {
        bool accepted = false;
        InFlight() {
            // 只锁登记，不串行业务；与 request_shutdown 同锁关闭新请求闸门。
            std::lock_guard<std::mutex> lk(g_bgMx);
            if (g_shutdown.load()) return;
            accepted = true;
            g_dispatchCount.fetch_add(1, std::memory_order_relaxed);
            const int now = g_inFlight.fetch_add(1, std::memory_order_relaxed) + 1;
            int peak = g_peakConcurrent.load(std::memory_order_relaxed);
            while (now > peak &&
                   !g_peakConcurrent.compare_exchange_weak(peak, now, std::memory_order_relaxed)) {}
        }
        ~InFlight() { if (accepted) g_inFlight.fetch_sub(1, std::memory_order_relaxed); }
    } inFlight;
    if (!inFlight.accepted) {
        // 生命周期探测保持可用，但绝不再触达已收尾的业务单例。
        if (request.path == "/api/ping")
            return "{\"ok\":true,\"app\":\"RLPlayer\",\"shuttingDown\":true}";
        return "{\"ok\":false,\"error\":\"系统退出中\"}";
    }
    rta::net::HttpCancellationScope httpCancel(&g_shutdown);
    // 统一走 handle_traced：rid / 动作轨迹 / 异常原因保留（D3）。
    return handle_traced(request, contentType);
}

int       rlapp::max_concurrent_dispatches() { return g_peakConcurrent.load(); }
long long rlapp::dispatch_count()            { return g_dispatchCount.load(); }
void rlapp::reset_dispatch_probe() {
    g_peakConcurrent.store(g_inFlight.load());
    g_dispatchCount.store(0);
}

namespace rlapp {
void set_upnp_caps_probe_override_for_test(bool active, bool ok,
                                            const std::string& friendlyName,
                                            const std::string& sink,
                                            const std::string& error) {
    std::lock_guard<std::mutex> lk(g_presetProbeHookMtx);
    g_presetUpnpHook.active = active;
    g_presetUpnpHook.ok = ok;
    g_presetUpnpHook.friendlyName = friendlyName;
    g_presetUpnpHook.sink = sink;
    g_presetUpnpHook.error = error;
}
void set_coreaudio_caps_probe_override_for_test(bool active,
                                                 const std::string& devId,
                                                 const std::string& name,
                                                 const std::vector<uint32_t>& rates,
                                                 bool airplay = false,
                                                 bool sharedOnly = false) {
    std::lock_guard<std::mutex> lk(g_presetProbeHookMtx);
    if (!active && devId.empty()) {
        g_presetCoreAudioHook.active = false;
        g_presetCoreAudioHook.byDevId.clear();
        return;
    }
    g_presetCoreAudioHook.active = true;
    if (!active) {
        g_presetCoreAudioHook.byDevId.erase(devId);
        return;
    }
    CoreAudioProbeMockEntry e;
    e.valid = true;
    e.name = name;
    e.rates = rates;
    e.airplay = airplay;
    e.sharedOnly = sharedOnly;
    g_presetCoreAudioHook.byDevId[devId] = std::move(e);
}
void reset_preset_probe_counts_for_test() {
    g_presetCoreAudioProbeCount.store(0, std::memory_order_relaxed);
}
int preset_coreaudio_probe_count_for_test() {
    return g_presetCoreAudioProbeCount.load(std::memory_order_relaxed);
}
}

bool rlapp::exit_requested() {
    return g_exitReq.load();
}

void rlapp::request_shutdown() {
    set_shutdown_flag();
}

void rlapp::stop_embedded() {
    // 尽早置 g_shutdown（与 g_bgMx 同锁，在幂等拦截前先置位，让在途或并发的后台任务立刻感知取消）
    set_shutdown_flag();
    // 幂等：壳可能因为「用户点退出」和「窗口关闭」各调一次。
    static std::atomic<bool> stopped{false};
    if (stopped.exchange(true)) return;

    // 在途请求防护 drain：等待当前正在 dispatch() 的 handler 真正返回
    static constexpr long long kInflightWaitHardCapMs = 2500;
    const auto drainStart = std::chrono::steady_clock::now();
    bool warned = false;
    while (g_inFlight.load(std::memory_order_relaxed) > 0) {
        const long long ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - drainStart).count();
        if (!warned && ms >= 1200) {
            warned = true;
            play_log("SHUTDOWN 在途 dispatch 超过 1.2s 仍未完全退出（剩余=" +
                     std::to_string(g_inFlight.load()) + "），继续等待到硬上限");
        }
        // 2026-11-24（关闭卡顿根治）：g_shutdown 已置位并取消在途 HTTP/解码，正常应在百毫秒内归零；
        // 若仍有不可取消请求（如慢队列 LLM socket）超过硬上限 2.5s，走 _Exit(0) 避免卡死与析构 UAF。
        if (ms >= kInflightWaitHardCapMs) {
            const int left = g_inFlight.load();
            std::ostringstream o;
            o << "SHUTDOWN dispatch drain 达到硬上限 " << kInflightWaitHardCapMs << "ms，仍有 "
              << left << " 个在途请求未归零 ⟹ 走 _Exit(0) 直接结束";
            play_log(o.str());
            std::fflush(stdout);
            std::fflush(stderr);
            rta::diag::run_marker().abandon("shutdown_inflight_timeout");
            std::_Exit(0);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    core_shutdown_common();
}

int rlapp::cli_main(int argc, char** argv) {
    uint16_t port = 8899;
    bool lan = false;
    // 2026-10-25（单进程原生化收口）：macOS 已全面采用 WKWebView 单进程应用（RLPlayer.app），
    // 不再使用浏览器端。CLI 入口 rtaweb 仅作无头测试工具，默认绝不自动 open 系统浏览器。
    bool noBrowser = true;
    std::string musicDir;   // --music-dir：直接指定库根（覆盖配置文件）
    // 端口解析（2026-10-25 修）：macOS 壳 tools/mac_host.mm:62 传的是 "--port=%u"（等号形式），
    // 旧代码只认 "--port N"（空格形式）→ 等号形式被静默忽略、永远绑 8899，
    // 于是壳里 8899..8910 的端口回退全是死代码（8899 被占时只能报「无法启动播放服务」）。
    // 现在两种形式都认；非法/越界值一律回落到默认 8899，绝不静默绑到 0（= 随机端口）。
    auto parse_port = [](const std::string& s, uint16_t& out) -> bool {
        if (s.empty()) return false;
        for (char ch : s) if (ch < '0' || ch > '9') return false;   // 只接受纯十进制（不接受 "-1"/"89x"）
        const long v = strtol(s.c_str(), nullptr, 10);
        if (v < 1 || v > 65535) return false;
        out = (uint16_t)v;
        return true;
    };
    for (int i = 1; i < argc; ++i) {
        const std::string k = argv[i];
        if (k == "--port" && i + 1 < argc) {
            uint16_t v = 0;
            if (parse_port(argv[++i], v)) port = v;
            else printf("!! --port 的值 \"%s\" 不是合法端口（1..65535），回落到默认 %u\n",
                        argv[i], (unsigned)port);
        }
        else if (k.rfind("--port=", 0) == 0) {
            uint16_t v = 0;
            if (parse_port(k.substr(7), v)) port = v;
            else printf("!! --port= 的值 \"%s\" 不是合法端口（1..65535），回落到默认 %u\n",
                        k.c_str() + 7, (unsigned)port);
        }
        else if (k == "--lan") lan = true;
        else if (k == "--no-browser") noBrowser = true;   // macOS .app 模式：界面已自动打开
        // 2026-10-26（二次 DEBUG 修，debug/20261026-01）：补 --music-dir / --music-dir=<dir>。
        //   此前只能靠 RLPLAYER_LIBRARY_DIR 或 rlplayer-library.conf.p<port> 指定库根，
        //   命令行传 --music-dir 会被静默忽略（用户以为生效了，实际扫的是别的目录）。
        else if (k == "--music-dir" && i + 1 < argc) musicDir = argv[++i];
        else if (k.rfind("--music-dir=", 0) == 0) musicDir = k.substr(12);
    }
    // 2026-10-23：把端口写进环境，供 Library 选择实例私有的库配置/索引文件名
    //（非 8899 实例用 .p<port> 后缀，避免自检沙箱与用户实例互相覆盖库根）。
    // ★ 2026-10-26 BUG 修复（用户截图：点侧栏「文件夹」显示「目录不存在」）的根因 (a)：
    //   本块原在 --music-dir 处理块**之后**。Library::confLeaf() 靠 RLPLAYER_PORT 决定
    //   文件名后缀，setenv 晚于 --music-dir ⟹ 后缀不生效 ⟹ 不管 --port 是多少，
    //   --music-dir 都会写进**默认实例**的 rlplayer-library.conf（用户真实那份），
    //   把用户的库根改掉。**必须**在任何 Library 写盘动作之前设好，别再把本块往下挪。
    {
        char pb[16]; std::snprintf(pb, sizeof(pb), "%u", (unsigned)port);
        ::setenv("RLPLAYER_PORT", pb, 1);   // Library 实例私有后缀（语义同 Windows）
    }
    // --music-dir：**替换**音乐库扫描根（不是数据目录 —— RLPLAYER_LIBRARY_DIR 是
    // 配置/索引的存放目录，语义不同，别混用）。这样 `rtaweb --music-dir X` 扫的就是 X，
    // 不会再去扫配置文件里遗留的旧根（2026-10-26 二次 DEBUG 实测：之前会叠加）。
    if (!musicDir.empty()) {
        // 2026-10-26 BUG 修复（根因 b/c 的入口侧）：先把用户给的值绝对化，再进库。
        //   Library::addRootEx() 现在**拒绝**相对路径（不变量），而 `--music-dir ./data`
        //   这种写法本身是合理的；这里转成绝对路径 ⟹ 从任何 cwd 启动都能工作，且存进
        //   conf 的是稳定绝对路径（不再随 .app 双击 cwd=/ 而漂移）。
        //   转换失败就保持原值，让 addRootEx 去拒并给出明确原因（不静默兜底）。
        {
            std::error_code ec;
            const fs::path abs = fs::absolute(fs::path(musicDir), ec);
            if (!ec) {
                std::error_code ec2;
                const fs::path norm = abs.lexically_normal();
                const std::string s = pathToUtf8(norm);
                if (!s.empty()) musicDir = s;
            }
        }
        auto& lib = Library::instance();
        const auto currentRoots = lib.roots();
        // 同一隔离实例重启不应先删根、清索引，再加回相同根。
        if (currentRoots.size() != 1 || currentRoots.front() != musicDir) {
            for (const auto& r : currentRoots) lib.removeRoot(r);
            const auto ar = lib.addRootEx(musicDir);
            if (!ar.ok) printf("!! --music-dir \"%s\" 加不进库：%s\n", musicDir.c_str(), ar.why.c_str());
            else printf("  音乐库根已设为：%s\n", musicDir.c_str());
        }
    }
    g_uiPort = port;
    g_lanOn  = lan;
    // 与 embedded 完全相同的初始化（库/配置/OPRA/代理/MetaStore/PEQ/设置/空库首扫）
    core_init_common();

    rta::net::WebUi ui;
    if (!ui.start(port, handle_traced, !lan)) {
        printf("!! 端口 %u 启动失败（被占用？）\n", (unsigned)port);
        return 1;
    }
    // CLI 形态：真的有本地监听在服务 → /api/net 可以如实说 http:true
    g_httpListening.store(true);
    core_log_startup_banner((unsigned)ui.port(), /*embedded=*/false);
    printf("RLPlayer 网页播放器\n");
    printf("  打开浏览器访问: http://127.0.0.1:%u/\n", (unsigned)ui.port());
    printf("  （只监听本机；播放会以独占模式接管音频设备）\n");
    // macOS .app 双击形态：无控制台可读，直接用默认浏览器打开界面
    //（Windows 的 WebView2 内置窗口由 RLPlayer.exe 启动器承担，mac 首版浏览器界面）
    if (!noBrowser) {
        const std::string url = "http://127.0.0.1:" + std::to_string((unsigned)ui.port()) + "/";
        if (::fork() == 0) { ::execl("/usr/bin/open", "open", url.c_str(), (char*)nullptr); ::_exit(127); }
    }
    // 优雅退出：Dock「退出」/ kill 发 SIGTERM/SIGINT → 置停止标志走正常收尾（铁律 2：不硬杀）
    ::signal(SIGINT, [](int){ g_exitReq.store(true); });
    ::signal(SIGTERM, [](int){ g_exitReq.store(true); });
    printf("  按 Ctrl+C 退出（或 Dock 图标右键 → 退出）\n");
    while (!g_exitReq.load()) { rta::diag::diag_beat(); std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
    // 无论 CLI 还是 embedded，均在退出入口尽早置 g_shutdown，通知全部后台任务与网络请求提前收尾
    set_shutdown_flag();
    // 退出顺序（2026-10-25 并发化配套）：
    //   先停 HTTP 控制面 —— handler 现在跑在工作线程里，stop() 会 shutdown 活跃连接并等
    //   连接表清空；然后才拆播放线程 / 库扫描线程。否则在途请求会访问正在析构的单例。
    ui.stop();
    g_httpListening.store(false);
    // 控制面已停 → 与 embedded 完全相同的协作收尾（播放/采集/预解码/扫描/写回/后台任务）
    core_shutdown_common();
    if (g_pre.th.joinable()) g_pre.th.detach();
    if (g_wb.th.joinable())  g_wb.th.detach();
    std::fflush(nullptr);
    std::_Exit(0);
}

// ---------------------------------------------------------------------------
// 独立 CLI 入口：rtaweb 可执行文件（add_executable(rtaweb tools/rtaweb.cpp)）用这个。
// 库构建形态（rlapp_core.cpp：#define RLPLAYER_EMBEDDED_LIBRARY）里屏蔽掉，
// 否则会和 rlapp_cli.cpp 的 main() 重复定义 —— 那是链接错误，不是"两个入口"。
// ---------------------------------------------------------------------------
#ifndef RLPLAYER_EMBEDDED_LIBRARY
int main(int argc, char** argv) {
    return rlapp::cli_main(argc, argv);
}
#endif
