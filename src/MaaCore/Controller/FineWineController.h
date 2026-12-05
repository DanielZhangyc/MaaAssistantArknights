#pragma once

#if ASST_WITH_FINEWINE

#include <cstdint>
#include <deque>
#include <string>
#include <utility>

#include "Common/AsstMsg.h"
#include "ControllerAPI.h"
#include "InstHelper.h"
#include "Platform/PlatformFactory.h"
#include "finewine_bridge.h"

namespace asst
{
class Assistant;

class FineWineController : public ControllerAPI, private InstHelper
{
public:
    FineWineController(const AsstCallback& callback, Assistant* inst, PlatformType type);
    virtual ~FineWineController() override;

    FineWineController(const FineWineController&) = delete;
    FineWineController& operator=(const FineWineController&) = delete;
    FineWineController(FineWineController&&) = delete;
    FineWineController& operator=(FineWineController&&) = delete;

public: // ControllerAPI
    virtual bool connect(const std::string& adb_path, const std::string& address, const std::string& config) override;
    virtual bool inited() const noexcept override;

    virtual const std::string& get_uuid() const override;

    virtual size_t get_pipe_data_size() const noexcept override { return 0; }

    virtual size_t get_version() const noexcept override { return 0; }

    virtual bool screencap(cv::Mat& image_payload, bool allow_reconnect = false) override;
    virtual bool screencap_for_preview(cv::Mat& image_payload, bool allow_reconnect = false) override;

    virtual bool start_game(const std::string& client_type) override;
    virtual bool stop_game(const std::string& client_type) override;

    virtual bool click(const Point& p) override;
    virtual bool input(const std::string& text) override;
    virtual bool swipe(
        const Point& p1,
        const Point& p2,
        int duration = 0,
        SwipeExtraDirection extra_swipe = SwipeExtraDirection::None,
        double slope_in = 1,
        double slope_out = 1,
        bool with_pause = false) override;

    virtual bool inject_input_event(const InputEvent& event) override;

    virtual bool press_esc() override;
    virtual void set_main_screen_recognition(bool on) override;
    virtual ControlFeat::Feat support_features() const noexcept override;

    virtual std::pair<int, int> get_screen_res() const noexcept override;

private:
    bool screencap_impl(cv::Mat& image_payload, bool move_cursor, bool allow_reconnect);
    bool reconnect_once();
    void disconnect_bridge() noexcept;
    void probe_popup_windows() const;
    void callback(AsstMsg msg, const json::value& details);

private:
    AsstCallback m_callback = nullptr;
    fw_bridge_t* m_bridge = nullptr;

    bool m_inited = false;
    std::string m_uuid;
    std::string m_sock_path;
    uint64_t m_target_wid = 0;
    uint32_t m_connect_flags = FW_CONNECT_DEFAULT;

    std::pair<int, int> m_screen_size = { 0, 0 };
    Point m_last_pointer_pos = { 0, 0 };

    std::deque<long long> m_screencap_cost;
    std::deque<double> m_screencap_cost_ms;
    int m_screencap_times = 0;

    bool m_main_screen_recognition = false;
};
} // namespace asst

#endif // ASST_WITH_FINEWINE
