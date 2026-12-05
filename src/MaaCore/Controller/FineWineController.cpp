#if ASST_WITH_FINEWINE

#include "FineWineController.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <future>
#include <numeric>
#include <ranges>
#include <string_view>
#include <thread>
#include <vector>

#include "Config/GeneralConfig.h"
#include "MaaUtils/NoWarningCV.hpp"
#include "SwipeHelper.hpp"
#include "Utils/Logger.hpp"
#include "Utils/StringMisc.hpp"

namespace asst
{
namespace
{
bool contains_icase(std::string_view haystack, std::string_view needle)
{
    if (needle.empty()) {
        return true;
    }
    std::string h(haystack);
    std::string n(needle);
    utils::tolowers(h);
    utils::tolowers(n);
    return h.find(n) != std::string::npos;
}

int window_selection_tier(const fw_window_info_t& w) noexcept
{
    if (w.visible && w.cg_wid != 0) {
        return 3;
    }
    if (w.visible) {
        return 2;
    }
    if (w.cg_wid != 0) {
        return 1;
    }
    return 0;
}

bool is_uds_disconnect_status(int rc) noexcept
{
    return rc == FW_ERR_NOT_CONNECTED || rc == FW_ERR_SOCKET_IO || rc == FW_ERR_NOT_FOUND;
}
} // namespace

FineWineController::FineWineController(
    const AsstCallback& callback,
    Assistant* inst,
    PlatformType type [[maybe_unused]]) :
    InstHelper(inst),
    m_callback(callback)
{
    LogTraceFunction;
}

FineWineController::~FineWineController()
{
    LogTraceFunction;
    disconnect_bridge();
}

void FineWineController::disconnect_bridge() noexcept
{
    m_inited = false;
    if (m_bridge) {
        fw_disconnect(m_bridge);
        m_bridge = nullptr;
    }
}

void FineWineController::callback(AsstMsg msg, const json::value& details)
{
    if (m_callback) {
        m_callback(msg, details, m_inst);
    }
}

void FineWineController::probe_popup_windows() const
{
    if (!m_bridge) {
        return;
    }
    std::array<fw_window_info_t, 16> popups {};
    const int count = fw_find_popup_windows(m_bridge, popups.data(), static_cast<int>(popups.size()));
    int visible_count = 0;
    int first_visible_idx = -1;
    for (int i = 0; i < count; ++i) {
        if (popups[i].visible && popups[i].cg_wid != 0) {
            if (first_visible_idx < 0) {
                first_visible_idx = i;
            }
            ++visible_count;
        }
    }
    if (visible_count > 0) {
        const auto& first = popups[first_visible_idx];
        Log.info(
            "FineWineController detected",
            visible_count,
            "visible sibling popup window(s); first wid=",
            first.wid,
            "cg_wid=",
            first.cg_wid,
            "title=",
            first.title);
    }
}

bool FineWineController::connect(const std::string& adb_path, const std::string& address, const std::string& config)
{
    LogTraceFunction;

    disconnect_bridge();
    m_uuid.clear();
    m_sock_path.clear();
    m_target_wid = 0;
    m_connect_flags = FW_CONNECT_DEFAULT;
    m_screen_size = { 0, 0 };
    m_last_pointer_pos = { 0, 0 };
    m_screencap_cost.clear();
    m_screencap_cost_ms.clear();
    m_screencap_times = 0;

    std::string cfg_sock_dir;
    std::string cfg_sock_path;
    uint64_t cfg_wid = 0;
    int32_t cfg_pid = 0;
    std::string cfg_process_name;
    std::string cfg_title;
    uint32_t flags = FW_CONNECT_DEFAULT;

    if (!config.empty()) {
        if (auto jopt = json::parse(config); jopt && jopt->is_object()) {
            const auto& obj = *jopt;
            if (auto v = obj.find<std::string>("sock_dir")) {
                cfg_sock_dir = *v;
            }
            if (auto v = obj.find<std::string>("sock_path")) {
                cfg_sock_path = *v;
            }
            if (auto v = obj.find<uint64_t>("wid")) {
                cfg_wid = *v;
            }
            if (auto v = obj.find<int32_t>("pid")) {
                cfg_pid = *v;
            }
            if (auto v = obj.find<std::string>("process_name")) {
                cfg_process_name = *v;
            }
            if (auto v = obj.find<std::string>("title")) {
                cfg_title = *v;
            }
            if (auto v = obj.find<uint32_t>("flags"); v && *v != 0) {
                flags = *v;
            }
            if (auto v = obj.find<bool>("capture_1x"); v && *v) {
                flags |= FW_CONNECT_CAPTURE_1X_NON_RETINA;
            }
        }
    }

    std::string sock_dir = cfg_sock_dir;
    if (sock_dir.empty() && !adb_path.empty()) {
        std::error_code ec;
        if (std::filesystem::is_directory(adb_path, ec)) {
            sock_dir = adb_path;
        }
    }
    if (sock_dir.empty()) {
        if (const char* env_dir = std::getenv("FINEWINE_AUTOMATION_DIR"); env_dir && env_dir[0] != '\0') {
            sock_dir = env_dir;
        }
    }

    std::string sock_path;
    uint64_t target_wid = cfg_wid;

    const auto emit_connect_error = [&](const char* what, const char* why) {
        callback(
            AsstMsg::ConnectionInfo,
            json::object {
                { "uuid", m_uuid },
                { "what", what },
                { "why", why },
                { "details",
                  json::object {
                      { "address", address },
                      { "sock_dir", sock_dir },
                      { "sock_path", sock_path },
                  } },
            });
    };

    if (!cfg_sock_path.empty()) {
        sock_path = cfg_sock_path;
    }
    else if (!address.empty() && (address.ends_with(".sock") || address.find('/') != std::string::npos)) {
        sock_path = address;
    }
    else if (const auto colon_pos = address.find(':'); colon_pos != std::string::npos) {
        const std::string_view addr_sv(address);
        int32_t parsed_pid = 0;
        uint64_t parsed_wid = 0;
        if (!utils::chars_to_number<int32_t, true>(addr_sv.substr(0, colon_pos), parsed_pid) || parsed_pid <= 0 ||
            !utils::chars_to_number<uint64_t, true>(addr_sv.substr(colon_pos + 1), parsed_wid)) {
            Log.error("FineWineController invalid <pid>:<wid> address:", address);
            emit_connect_error("ConnectFailed", "Invalid <pid>:<wid> address");
            return false;
        }
        if (sock_dir.empty()) {
            Log.error("FineWineController missing socket directory for address:", address);
            emit_connect_error("ConnectFailed", "Missing FineWine automation directory");
            return false;
        }
        sock_path = (std::filesystem::path(sock_dir) / std::format("winemac-{}.sock", parsed_pid)).string();
        target_wid = parsed_wid;
    }
    else if (address.empty() || address == "auto") {
        if (sock_dir.empty()) {
            Log.error("FineWineController cannot auto-discover: FINEWINE_AUTOMATION_DIR / sock_dir is empty");
            emit_connect_error("ConnectFailed", "Missing FineWine automation directory");
            return false;
        }

        std::array<fw_window_info_t, 64> wins {};
        const int count = fw_discover_windows(sock_dir.c_str(), wins.data(), static_cast<int>(wins.size()));
        if (count < 0) {
            const char* err_str = fw_strerror(count);
            Log.error("FineWineController fw_discover_windows failed:", count, err_str);
            emit_connect_error("ConnectFailed", err_str);
            return false;
        }

        int best_idx = -1;
        int best_tier = -1;
        double best_area = -1.0;

        for (int i = 0; i < count; ++i) {
            const auto& w = wins[i];
            if (cfg_pid > 0 && w.pid != cfg_pid) {
                continue;
            }
            if (cfg_wid != 0 && w.wid != cfg_wid) {
                continue;
            }
            if (!cfg_process_name.empty() && !contains_icase(w.process_name, cfg_process_name)) {
                continue;
            }
            if (!cfg_title.empty() && std::string_view(w.title).find(cfg_title) == std::string_view::npos) {
                continue;
            }

            const int tier = window_selection_tier(w);
            const double area = w.client_w * w.client_h;
            if (best_idx < 0 || tier > best_tier || (tier == best_tier && area > best_area)) {
                best_idx = i;
                best_tier = tier;
                best_area = area;
            }
        }

        if (best_idx < 0) {
            Log.error("FineWineController found no matching window in:", sock_dir);
            emit_connect_error("ConnectFailed", "No matching FineWine window found");
            return false;
        }

        sock_path = wins[best_idx].sock_path;
        target_wid = wins[best_idx].wid;
    }
    else {
        int32_t parsed_pid = 0;
        if (!utils::chars_to_number<int32_t, true>(address, parsed_pid) || parsed_pid <= 0) {
            Log.error("FineWineController invalid address:", address);
            emit_connect_error("ConnectFailed", "Invalid FineWine address");
            return false;
        }
        if (sock_dir.empty()) {
            Log.error("FineWineController missing socket directory for pid:", parsed_pid);
            emit_connect_error("ConnectFailed", "Missing FineWine automation directory");
            return false;
        }
        sock_path = (std::filesystem::path(sock_dir) / std::format("winemac-{}.sock", parsed_pid)).string();
    }

    int status = FW_OK;
    m_bridge = fw_connect_ex(sock_path.c_str(), target_wid, flags, &status);
    if (!m_bridge) {
        const char* err_str = fw_strerror(status);
        Log.error("FineWineController fw_connect_ex failed:", sock_path, "wid=", target_wid, "status=", status, err_str);
        const char* what = (status == FW_ERR_TCC_DENIED) ? "ScreenCapturePermissionDenied" : "ConnectFailed";
        emit_connect_error(what, err_str);
        return false;
    }

    fw_window_info_t info {};
    const int info_rc = fw_get_window_info(m_bridge, &info);
    if (info_rc != FW_OK) {
        const char* err_str = fw_strerror(info_rc);
        Log.error("FineWineController fw_get_window_info failed after connect:", info_rc, err_str);
        emit_connect_error("ConnectFailed", err_str);
        disconnect_bridge();
        return false;
    }

    if (!info.visible) {
        Log.warn("FineWineController target window is minimized or invisible on connect, wid=", info.wid);
        emit_connect_error("WindowMinimized", "Target window is minimized or invisible");
        disconnect_bridge();
        return false;
    }

    m_uuid = std::format("finewine:{}:{}", info.pid, info.wid);
    m_sock_path = info.sock_path[0] != '\0' ? std::string(info.sock_path) : sock_path;
    m_target_wid = info.wid;
    m_connect_flags = flags;

    probe_popup_windows();

    uint8_t* buf = nullptr;
    int w = 0;
    int h = 0;
    int stride = 0;
    fw_frame_stats_t stats {};
    const int cap_rc = fw_screencap_bgr(m_bridge, &buf, &w, &h, &stride, &stats);
    if (buf) {
        fw_free_frame(buf);
        buf = nullptr;
    }
    if (cap_rc != FW_OK || w <= 0 || h <= 0 || stride < w * 3) {
        const char* err_str = fw_strerror(cap_rc);
        Log.error("FineWineController initial fw_screencap_bgr failed:", cap_rc, err_str);
        const char* what = (cap_rc == FW_ERR_TCC_DENIED)
                               ? "ScreenCapturePermissionDenied"
                               : (cap_rc == FW_ERR_WINDOW_MINIMIZED ? "WindowMinimized" : "ConnectFailed");
        emit_connect_error(what, err_str);
        disconnect_bridge();
        return false;
    }

    m_screen_size = { w, h };
    m_inited = true;
    Log.info("FineWineController connected:", m_uuid, "res=", w, "x", h, "pipeline=", stats.pipeline);
    return true;
}

bool FineWineController::reconnect_once()
{
    if (m_sock_path.empty()) {
        return false;
    }

    Log.warn("FineWineController attempting single reconnect to:", m_sock_path, "wid=", m_target_wid);
    disconnect_bridge();

    int status = FW_OK;
    m_bridge = fw_connect_ex(m_sock_path.c_str(), m_target_wid, m_connect_flags, &status);
    if (!m_bridge) {
        Log.error("FineWineController reconnect failed:", status, fw_strerror(status));
        return false;
    }

    fw_window_info_t info {};
    const int info_rc = fw_get_window_info(m_bridge, &info);
    if (info_rc != FW_OK || !info.visible) {
        Log.warn("FineWineController reconnect window unusable, rc=", info_rc, "visible=", info.visible);
        disconnect_bridge();
        return false;
    }

    m_uuid = std::format("finewine:{}:{}", info.pid, info.wid);
    m_target_wid = info.wid;
    m_inited = true;
    return true;
}

bool FineWineController::inited() const noexcept
{
    return m_inited && m_bridge != nullptr;
}

const std::string& FineWineController::get_uuid() const
{
    return m_uuid;
}

bool FineWineController::screencap(cv::Mat& image_payload, bool allow_reconnect)
{
    return screencap_impl(image_payload, true, allow_reconnect);
}

bool FineWineController::screencap_for_preview(cv::Mat& image_payload, bool allow_reconnect)
{
    return screencap_impl(image_payload, false, allow_reconnect);
}

bool FineWineController::screencap_impl(cv::Mat& image_payload, bool move_cursor, bool allow_reconnect)
{
    LogTraceFunction;

    if (!m_bridge) {
        if (!allow_reconnect || !reconnect_once()) {
            return false;
        }
    }

    fw_window_info_t info {};
    int info_rc = fw_get_window_info(m_bridge, &info);
    if (is_uds_disconnect_status(info_rc) && allow_reconnect) {
        if (reconnect_once()) {
            info_rc = fw_get_window_info(m_bridge, &info);
        }
    }
    if (info_rc != FW_OK) {
        Log.error("FineWineController fw_get_window_info failed:", info_rc, fw_strerror(info_rc));
        return false;
    }
    if (!info.visible) {
        Log.warn("FineWineController window is minimized or invisible; rejecting stale frame");
        return false;
    }

    probe_popup_windows();

    if (move_cursor && m_screen_size.first > 0 && m_screen_size.second > 0) {
        if (m_main_screen_recognition) {
            const int cx = m_screen_size.first / 2;
            const int cy = m_screen_size.second / 2;
            (void)fw_mouse_move(m_bridge, cx, cy);
            m_last_pointer_pos = { cx, cy };
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        else {
            const int cx = 0;
            const int cy = m_screen_size.second - 1;
            (void)fw_mouse_move(m_bridge, cx, cy);
            m_last_pointer_pos = { cx, cy };
            std::this_thread::sleep_for(std::chrono::milliseconds(34));
        }
    }

    const auto start_time = std::chrono::steady_clock::now();
    uint8_t* buf = nullptr;
    int w = 0;
    int h = 0;
    int stride = 0;
    fw_frame_stats_t stats {};

    int cap_rc = fw_screencap_bgr(m_bridge, &buf, &w, &h, &stride, &stats);
    if (is_uds_disconnect_status(cap_rc) && allow_reconnect) {
        if (buf) {
            fw_free_frame(buf);
            buf = nullptr;
        }
        if (reconnect_once()) {
            cap_rc = fw_screencap_bgr(m_bridge, &buf, &w, &h, &stride, &stats);
        }
    }
    const double cost_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_time).count();
    const auto cost = static_cast<long long>(cost_ms);

    if (cap_rc != FW_OK || !buf || w <= 0 || h <= 0 || stride < w * 3) {
        if (buf) {
            fw_free_frame(buf);
        }
        Log.error("FineWineController fw_screencap_bgr failed:", cap_rc, fw_strerror(cap_rc));
        return false;
    }

    if (m_screen_size.first > 0 && m_screen_size.second > 0 &&
        (w != m_screen_size.first || h != m_screen_size.second)) {
        fw_free_frame(buf);
        Log.warn(
            "FineWineController screencap size changed from",
            m_screen_size.first,
            "x",
            m_screen_size.second,
            "to",
            w,
            "x",
            h,
            "- invalidating connection");
        disconnect_bridge();
        callback(
            AsstMsg::ConnectionInfo,
            json::object {
                { "uuid", m_uuid },
                { "what", "ResolutionChanged" },
                { "why", "Screencap size changed" },
                { "details",
                  json::object {
                      { "width", w },
                      { "height", h },
                  } },
            });
        return false;
    }

    cv::Mat(h, w, CV_8UC3, buf, static_cast<size_t>(stride)).copyTo(image_payload);
    fw_free_frame(buf);

    m_screen_size = { w, h };

    auto round_2dp = [](double v) noexcept {
        return std::round(v * 100.0) / 100.0;
    };

    const bool is_first_screencap = m_screencap_cost.empty();
    m_screencap_cost.emplace_back(cost);
    m_screencap_cost_ms.emplace_back(cost_ms);
    if (m_screencap_cost.size() > 30) {
        m_screencap_cost.pop_front();
    }
    if (m_screencap_cost_ms.size() > 30) {
        m_screencap_cost_ms.pop_front();
    }
    m_screencap_times = (m_screencap_times + 1) % 10;

    if (is_first_screencap) {
        callback(
            AsstMsg::ConnectionInfo,
            json::object {
                { "uuid", m_uuid },
                { "what", "FastestWayToScreencap" },
                { "details",
                  json::object {
                      { "method", "FineWineSCK" },
                      { "cost", cost },
                      { "cost_ms", round_2dp(cost_ms) },
                  } },
            });
    }

    if (is_first_screencap || m_screencap_times == 0) {
        const auto [min_cost, max_cost] = std::ranges::minmax(m_screencap_cost);
        const auto avg_cost = std::accumulate(m_screencap_cost.begin(), m_screencap_cost.end(), 0LL) /
                              static_cast<long long>(m_screencap_cost.size());
        const auto [min_cost_ms, max_cost_ms] = std::ranges::minmax(m_screencap_cost_ms);
        const double avg_cost_ms = std::accumulate(m_screencap_cost_ms.begin(), m_screencap_cost_ms.end(), 0.0) /
                                   static_cast<double>(m_screencap_cost_ms.size());
        callback(
            AsstMsg::ConnectionInfo,
            json::object {
                { "uuid", m_uuid },
                { "what", "ScreencapCost" },
                { "details",
                  json::object {
                      { "min", min_cost },
                      { "avg", avg_cost },
                      { "max", max_cost },
                      { "min_ms", round_2dp(min_cost_ms) },
                      { "avg_ms", round_2dp(avg_cost_ms) },
                      { "max_ms", round_2dp(max_cost_ms) },
                  } },
            });
    }

    return true;
}

bool FineWineController::start_game(const std::string& client_type [[maybe_unused]])
{
    if (!inited()) {
        return false;
    }
    Log.info("StartGame is not supported on FineWine (assuming running)");
    return true;
}

bool FineWineController::stop_game(const std::string& client_type [[maybe_unused]])
{
    Log.warn("stop_game is not supported on FineWineController");
    return false;
}

bool FineWineController::click(const Point& p)
{
    LogTraceFunction;
    if (!m_bridge) {
        return false;
    }
    Log.trace("FineWineController click:", p);

    m_last_pointer_pos = p;
    if (fw_mouse_move(m_bridge, p.x, p.y) != FW_OK) {
        return false;
    }
    const bool down_ok = fw_mouse_down(m_bridge, p.x, p.y, FW_MOUSE_LEFT) == FW_OK;
    if (!down_ok) {
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(TouchHoldMs));
    const bool up_ok = fw_mouse_up(m_bridge, p.x, p.y, FW_MOUSE_LEFT) == FW_OK;
    std::this_thread::sleep_for(std::chrono::milliseconds(TouchHoldMs));
    return up_ok;
}

bool FineWineController::input([[maybe_unused]] const std::string& text)
{
    Log.warn("input is not supported on FineWineController");
    return false;
}

bool FineWineController::swipe(
    const Point& p1,
    const Point& p2,
    int duration,
    SwipeExtraDirection extra_swipe,
    double slope_in,
    double slope_out,
    bool with_pause)
{
    LogTraceFunction;
    if (!m_bridge) {
        return false;
    }

    int x1 = p1.x;
    int y1 = p1.y;
    const int x2 = p2.x;
    const int y2 = p2.y;

    const auto width = m_screen_size.first;
    const auto height = m_screen_size.second;

    if (width > 0 && height > 0) {
        if (x1 < 0 || x1 >= width || y1 < 0 || y1 >= height) {
            Log.warn("swipe point1 is out of range", x1, y1);
            x1 = std::clamp(x1, 0, width - 1);
            y1 = std::clamp(y1, 0, height - 1);
        }
    }

    Log.trace("FineWineController swipe", p1, p2, duration, extra_swipe, slope_in, slope_out);

    int last_x = x1;
    int last_y = y1;
    m_last_pointer_pos = { x1, y1 };

    if (fw_mouse_move(m_bridge, x1, y1) != FW_OK || fw_mouse_down(m_bridge, x1, y1, FW_MOUSE_LEFT) != FW_OK) {
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(TouchHoldMs));

    const auto& opt = Config.get_options();
    const int actual_duration = duration > 0 ? duration : opt.minitouch_swipe_default_duration;

    bool need_pause = with_pause;
    std::future<void> pause_future;

    auto bounds_check = [width, height](int x, int y) {
        if (width <= 0 || height <= 0) {
            return true;
        }
        return x >= 0 && x < width && y >= 0 && y < height;
    };

    auto tick_start = std::chrono::steady_clock::now();
    int move_step = 0;
    auto move_func = [this, &tick_start, &move_step, &last_x, &last_y](int x, int y) {
        const bool ret = fw_mouse_move(m_bridge, x, y) == FW_OK;
        last_x = x;
        last_y = y;
        m_last_pointer_pos = { x, y };
        high_res_sleep_until(tick_start + ++move_step * std::chrono::milliseconds(SwipeIntervalMs));
        return ret;
    };

    auto pause_check = [&opt](int cur_x, int cur_y, int start_x, int start_y) {
        return std::hypot(static_cast<double>(cur_x - start_x), static_cast<double>(cur_y - start_y)) >
               opt.swipe_with_pause_required_distance;
    };

    auto pause_action = [this, &pause_future]() {
        pause_future = std::async(std::launch::async, [this]() { (void)press_esc(); });
    };

    auto do_swipe = [&](int _x1, int _y1, int _x2, int _y2, int _duration) -> bool {
        tick_start = std::chrono::steady_clock::now();
        move_step = 0;
        if (need_pause) {
            return interpolate_swipe_with_pause(
                _x1,
                _y1,
                _x2,
                _y2,
                _duration,
                SwipeIntervalMs,
                slope_in,
                slope_out,
                move_func,
                bounds_check,
                pause_check,
                [&]() {
                    need_pause = false;
                    pause_action();
                });
        }
        return interpolate_swipe(
            _x1,
            _y1,
            _x2,
            _y2,
            _duration,
            SwipeIntervalMs,
            slope_in,
            slope_out,
            move_func,
            bounds_check);
    };

    if (!do_swipe(x1, y1, x2, y2, actual_duration)) {
        LogWarn << "failed during main swipe movement";
        (void)fw_mouse_up(m_bridge, last_x, last_y, FW_MOUSE_LEFT);
        if (pause_future.valid()) {
            pause_future.wait();
        }
        return false;
    }

    if (extra_swipe != SwipeExtraDirection::None && opt.minitouch_extra_swipe_duration > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(opt.minitouch_swipe_extra_end_delay));
        const auto offset = extra_swipe_offset(extra_swipe, opt.minitouch_extra_swipe_dist);
        if (!do_swipe(x2, y2, x2 + offset.x, y2 + offset.y, opt.minitouch_extra_swipe_duration)) {
            LogWarn << "failed during extra swipe movement";
        }
    }

    if (pause_future.valid()) {
        pause_future.wait();
    }

    const bool up_ok = fw_mouse_up(m_bridge, last_x, last_y, FW_MOUSE_LEFT) == FW_OK;
    std::this_thread::sleep_for(std::chrono::milliseconds(TouchHoldMs));
    return up_ok;
}

bool FineWineController::inject_input_event(const InputEvent& event)
{
    LogTraceFunction;
    if (!m_bridge) {
        return false;
    }

    switch (event.type) {
    case InputEvent::Type::TOUCH_DOWN:
        m_last_pointer_pos = event.point;
        return fw_mouse_move(m_bridge, event.point.x, event.point.y) == FW_OK &&
               fw_mouse_down(m_bridge, event.point.x, event.point.y, FW_MOUSE_LEFT) == FW_OK;
    case InputEvent::Type::TOUCH_UP:
        return fw_mouse_up(m_bridge, m_last_pointer_pos.x, m_last_pointer_pos.y, FW_MOUSE_LEFT) == FW_OK;
    case InputEvent::Type::TOUCH_MOVE:
        m_last_pointer_pos = event.point;
        return fw_mouse_move(m_bridge, event.point.x, event.point.y) == FW_OK;
    case InputEvent::Type::KEY_DOWN:
        return fw_key_down(m_bridge, event.keycode) == FW_OK;
    case InputEvent::Type::KEY_UP:
        return fw_key_up(m_bridge, event.keycode) == FW_OK;
    case InputEvent::Type::WAIT_MS:
        std::this_thread::sleep_for(std::chrono::milliseconds(event.milisec));
        return true;
    case InputEvent::Type::TOUCH_RESET:
    case InputEvent::Type::COMMIT:
        return true;
    case InputEvent::Type::UNKNOWN:
    default:
        Log.error("unknown input event type");
        return false;
    }
}

bool FineWineController::press_esc()
{
    LogTraceFunction;
    if (!m_bridge) {
        return false;
    }
    return fw_key_press(m_bridge, 0x1B, 50) == FW_OK;
}

void FineWineController::set_main_screen_recognition(bool on)
{
    m_main_screen_recognition = on;
}

ControlFeat::Feat FineWineController::support_features() const noexcept
{
    return ControlFeat::PRECISE_SWIPE | ControlFeat::SWIPE_WITH_PAUSE;
}

std::pair<int, int> FineWineController::get_screen_res() const noexcept
{
    return m_screen_size;
}
} // namespace asst

#endif // ASST_WITH_FINEWINE
