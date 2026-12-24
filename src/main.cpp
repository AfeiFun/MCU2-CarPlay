#include "airplay/airplay_session.h"
#include "airplay/hap_crypto.h"
#include "app/link_arbiter.h"
#include "app/phone_link.h"
#include "app/session_hub.h"
#include "app/wireless_link.h"
#include "apple/lockdown.h"
#include "apple/mfi_auth.h"
#include "audio/audio_engine.h"
#include "common/display_layout.h"
#include "common/log.h"
#include "config/phone_book.h"
#include "config/settings.h"
#include "input/touch_input.h"
#include "input/touch_router.h"
#include "net/lwip_stack.h"
#include "oem_icon.h" // generated from assets/icon_settings.png
#include "tesla/media_panel.h"
#include "ui/app_ui.h"
#include "usb/usb_host.h"
#include "video/egl_renderer.h"
#include "video/vaapi_decoder.h"

#include <atomic>
#include <csignal>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {

constexpr const char* kTag = "main";
std::atomic<bool> g_stop{false};

void on_signal(int sig) {
    (void)sig;
    g_stop.store(true);
}

void print_usage(const char* argv0) {
    std::fprintf(stderr,
        "Tesla MCU2 Native CarPlay Daemon (carplayd): cable, optionally also wireless\n"
        "Usage: %s [options]\n"
        "  --mfi-dir DIR       Directory with certificate.p7b & identity.pk8 (default: /run/thirdparty/carplay/mfi)\n"
        "  --state-dir DIR     Persistent state/pairings dir (default: /home/thirdparty/carplay/state)\n"
        "  --geom-file PATH    QtCar i2v geometry file (default: /opt/games/run/i2v/chromium.touch-WebApp.tesla.carplay-cid.geometry)\n"
        "  --shell-sock PATH   carplay-shell control socket for direct composite (default: /run/thirdparty/carplay/shell.sock)\n"
        "  --overlay-window    Use legacy floating TeslaTest overlay instead of direct WebApp.tesla.carplay composite\n"
        "  --touch-dev PATH    Touch evdev node (default: /dev/input/event1)\n"
        "  --audio-mode MODE   media1 (default) or media0\n"
        "  --font PATH         UI font with Chinese glyphs (default: search the system fonts)\n"
        "  --hevc              Start with H.265 regardless of the saved setting\n"
        "  --no-hevc           Start with H.264 regardless of the saved setting\n"
        "  --no-mic            Disable microphone uplink\n"
        "  --no-media-panel    Disable ChromiumAdapter media panel sync\n"
        "  --wireless          Start with wireless as the fallback for the cable, regardless of the saved setting\n"
        "  --no-wireless       Start with the cable only, regardless of the saved setting\n"
        "  --bt-mac MAC        Only ever connect this phone wirelessly (default: any paired one)\n"
        "  --bt-overlay PATH   bsa-dg-overlay.sh, applied before Bluetooth is first used (default: none)\n"
        "  --headless          Run without X11/EGL/touch (protocol/audio bench mode)\n"
        "  --debug             Enable verbose logging (default: warnings and errors only)\n",
        argv0);
}

} // namespace

int main(int argc, char** argv) {
    using namespace carplay;

    std::string mfi_dir = "/run/thirdparty/carplay/mfi";
    std::string state_dir = "/home/thirdparty/carplay/state";
    std::string geom_file = "/opt/games/run/i2v/chromium.touch-WebApp.tesla.carplay-cid.geometry";
    std::string shell_sock = "/run/thirdparty/carplay/shell.sock";
    std::string touch_dev = "/dev/input/event1";
    AudioMode audio_mode = AudioMode::Media1;
    std::string font_path;
    int hevc_override = -1; // -1 = use the saved setting
    bool use_mic = true;
    bool use_media_panel = true;
    bool headless = false;
    int wireless_override = -1; // -1 = use the saved setting
    std::string wireless_bt_mac;
    std::string bt_overlay_script;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--mfi-dir" && i + 1 < argc) mfi_dir = argv[++i];
        else if (arg == "--state-dir" && i + 1 < argc) state_dir = argv[++i];
        else if (arg == "--geom-file" && i + 1 < argc) geom_file = argv[++i];
        else if (arg == "--shell-sock" && i + 1 < argc) shell_sock = argv[++i];
        else if (arg == "--overlay-window") shell_sock.clear();
        else if (arg == "--touch-dev" && i + 1 < argc) touch_dev = argv[++i];
        else if (arg == "--audio-mode" && i + 1 < argc) {
            std::string m = argv[++i];
            if (m == "media0") audio_mode = AudioMode::Media0;
            else if (m == "media1") audio_mode = AudioMode::Media1;
            else { print_usage(argv[0]); return 2; }
        } else if (arg == "--font" && i + 1 < argc) font_path = argv[++i];
        else if (arg == "--hevc") hevc_override = 1;
        else if (arg == "--no-hevc") hevc_override = 0;
        else if (arg == "--no-mic") use_mic = false;
        else if (arg == "--no-media-panel") use_media_panel = false;
        else if (arg == "--wireless") wireless_override = 1;
        else if (arg == "--no-wireless") wireless_override = 0;
        else if (arg == "--bt-overlay" && i + 1 < argc) bt_overlay_script = argv[++i];
        else if (arg == "--bt-mac" && i + 1 < argc) wireless_bt_mac = argv[++i];
        else if (arg == "--headless") headless = true;
        else if (arg == "--debug") set_log_level(LogLevel::Debug);
        else if (arg == "--help" || arg == "-h") { print_usage(argv[0]); return 0; }
        else { print_usage(argv[0]); return 2; }
    }

    std::signal(SIGPIPE, SIG_IGN);
    // Reset any inherited low priority (e.g. nice=+10 from sshd) so worker threads start at NI=0
    ::setpriority(PRIO_PROCESS, 0, 0);
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    ::mkdir(state_dir.c_str(), 0700);
    std::string pairings_dir = state_dir + "/pairings";
    ::mkdir(pairings_dir.c_str(), 0700);

    const std::string settings_path = state_dir + "/settings.properties";
    std::mutex settings_mu;
    Settings settings = load_settings(settings_path);
    if (hevc_override >= 0) settings.hevc = hevc_override == 1;
    if (wireless_override >= 0) {
        settings.connection = wireless_override == 1 ? ConnectionMode::PreferWired : ConnectionMode::WiredOnly;
    }
    PhoneBook phone_book(state_dir);

    LOGI(kTag, "Starting carplayd (audio=%s wireless=%d size=%d fps=%d hevc=%d bg_render=%d media_panel=%d mic=%d panel=%d headless=%d)",
         audio_mode == AudioMode::Media1 ? "media1" : "media0",
         settings.connection == ConnectionMode::PreferWired ? 1 : 0,
         settings.size_level, settings.fps, settings.hevc ? 1 : 0,
         settings.bg_render ? 1 : 0, settings.media_panel ? 1 : 0,
         use_mic ? 1 : 0, use_media_panel ? 1 : 0, headless ? 1 : 0);

    // 1. Load Offline MFi 3.0 credentials
    MfiAuth mfi;
    if (!mfi.load(mfi_dir + "/certificate.p7b", mfi_dir + "/identity.pk8")) {
        LOGE(kTag, "No usable MFi credentials (certificate.p7b + identity.pk8) in %s; see README", mfi_dir.c_str());
        return 1;
    }

    // 2. Load/create persistent AirPlay HAP Ed25519 identity
    AirPlayPairingStore hap_store;
    if (!hap_store.load_or_create(state_dir + "/airplay_identity.properties")) {
        LOGE(kTag, "Failed to initialize AirPlay identity store");
        return 1;
    }

    // Written on the USB thread, read by others: the phone that is plugged in now.
    std::mutex phone_mu;
    std::string cable_phone_id;
    // What the last connection over each link was made with: its server is set up on one thread and
    // reports its session on another.
    std::atomic<int> wired_fps{60}, wireless_fps{60};

    UsbHost usb;
    LinkArbiter arbiter;
    arbiter.set_wireless_enabled(settings.connection == ConnectionMode::PreferWired);
    std::unique_ptr<WirelessLink> wireless; // created below, lives until the end
    std::atomic<LinkKind> session_link{LinkKind::None};

    // 3. UI (waiting page + settings drawer) + Video Decoder + EGL Renderer + Passive Touch
    std::unique_ptr<AppUi> ui;
    VaapiDecoder decoder;
    std::unique_ptr<EglRenderer> renderer;
    std::unique_ptr<TouchRouter> touch_router;
    std::unique_ptr<TouchInput> touch;
    // Frames still in the decoder when a session ends must not bring the old picture back.
    std::atomic<bool> video_live{false};
    auto show_frame = [&](std::shared_ptr<DecodedVideoFrame> frame) {
        if (video_live.load()) renderer->push_frame(std::move(frame));
    };

    auto refresh_phones = [&]() {
        if (!ui) return;
        std::vector<PairedPhone> phones = phone_book.list(wireless ? wireless->phones() : std::vector<PairedPhone>());
        const std::string wireless_id = wireless ? wireless->current_phone_id() : std::string();
        std::lock_guard<std::mutex> lk(phone_mu);
        ui->set_phones(std::move(phones), cable_phone_id, wireless_id);
    };

    std::unique_ptr<MediaPanelBridge> media_panel;
    if (use_media_panel) {
        media_panel = std::make_unique<MediaPanelBridge>(18777, 9001);
        media_panel->set_enabled(settings.media_panel);
        media_panel->start();
    }

    if (!headless) {
        UiActions actions;
        actions.apply = [&](const Settings& s) {
            if (!save_settings(settings_path, s)) return ApplyResult::Failed;
            bool need_reconnect = false;
            {
                std::lock_guard<std::mutex> lk(settings_mu);
                need_reconnect = s.needs_reconnect(settings);
                settings = s;
            }
            if (renderer) renderer->set_bg_render(s.bg_render);
            if (media_panel) media_panel->set_enabled(s.media_panel);
            arbiter.set_wireless_enabled(s.connection == ConnectionMode::PreferWired);
            LOGI(kTag, "settings saved: wireless=%d size=%d fps=%d hevc=%d bg_render=%d media_panel=%d (reconnect=%d)",
                 s.connection == ConnectionMode::PreferWired ? 1 : 0,
                 s.size_level, s.fps, s.hevc ? 1 : 0, s.bg_render ? 1 : 0, s.media_panel ? 1 : 0,
                 need_reconnect ? 1 : 0);
            if (!need_reconnect) return ApplyResult::Applied;
            // /info is only read at session start.
            if (!wireless->current_phone_id().empty()) {
                wireless->restart_session();
                if (session_link.load() == LinkKind::Wireless) {
                    return s.connection == ConnectionMode::PreferWired ? ApplyResult::Restarting : ApplyResult::Saved;
                }
            }
            if (!usb.is_connected()) return ApplyResult::Saved;
            arbiter.cable_restarting(now_ms());
            usb.request_restart();
            return ApplyResult::Restarting;
        };
        actions.forget_phone = [&](const std::string& wired_id, const std::string& wireless_id) {
            bool wired = !wired_id.empty();
            {
                std::lock_guard<std::mutex> lk(phone_mu);
                if (wired_id == cable_phone_id) wired = false; // plugged in meanwhile
            }
            if (wired) phone_book.forget(wired_id);
            if (!wireless_id.empty() && wireless_id != wireless->current_phone_id()) {
                wireless->forget(wireless_id);
                phone_book.forget(wireless_id);
            }
            refresh_phones();
        };
        actions.pair_wireless = [&](bool on) { wireless->set_pairing(on); };
        ui = std::make_unique<AppUi>(font_path, std::move(actions));
        ui->set_saved_settings(settings);

        renderer = std::make_unique<EglRenderer>(geom_file, *ui, shell_sock);
        renderer->set_bg_render(settings.bg_render);
        decoder.set_callbacks(show_frame, nullptr);
        decoder.start();
        renderer->start();
    }

    // 4. Audio Engine (media1 or media0 output + on-demand mic)
    AudioEngine audio(audio_mode);
    audio.start();

    // 6. USB Host + Userspace lwIP IPv6 (fe80::2) + AirPlay2 Server
    LwipStack lwip;
    lwip.set_io(
        [&](const uint8_t* frame, size_t len) { return usb.send_ncm_frame(frame, len); },
        [&]() { usb.wake(); });

    AirPlayServerConfig ap_cfg;
    ap_cfg.microphone = use_mic;
    if (!headless) {
        ap_cfg.oem_icon_label = "投屏设置";
        ap_cfg.oem_icon_png.assign(kOemIconPng, kOemIconPng + sizeof(kOemIconPng));
    }

    // The app's side of a CarPlay session, whichever link it runs over (see SessionHub).
    SessionHub* hub_ptr = nullptr;
    AirPlayCallbacks ap_cbs;
    ap_cbs.on_session_state = [&](bool active, const SessionPhone& phone) {
        const LinkKind link = hub_ptr->active_link();
        const bool on_air = link == LinkKind::Wireless;
        LOGI(kTag, "%s CarPlay session %s", on_air ? "Wireless" : "Wired", active ? "ACTIVE" : "ENDED");
        session_link.store(active ? link : LinkKind::None);
        if (!on_air) arbiter.cable_session(active, now_ms());
        if (active) {
            std::string id;
            if (on_air) {
                id = wireless->current_phone_id();
            } else {
                std::lock_guard<std::mutex> lk(phone_mu);
                id = cable_phone_id;
            }
            phone_book.remember(id, phone.name, phone.controller_id, phone.device_id);
        }
        if (ui) {
            ui->set_session(active, phone.name, on_air ? wireless_fps.load() : wired_fps.load(), link);
            if (!active && !on_air) ui->set_phase(usb.is_connected() ? LinkPhase::Connecting : LinkPhase::WaitingUsb);
            refresh_phones();
        }
        if (!active) {
            video_live.store(false);
            if (renderer) renderer->clear_video();
            decoder.reset();
            if (media_panel) media_panel->clear();
        }
    };
    ap_cbs.on_video_config = [&](VideoCodec codec, const Bytes& extra) {
        if (headless) return;
        video_live.store(true);
        ui->set_video_info(codec == VideoCodec::H265 ? "H.265" : "H.264");
        decoder.push_config(codec, extra);
    };
    ap_cbs.on_video_frame = [&](const Bytes& nalus) {
        if (!headless) decoder.push_packet(nalus);
    };
    ap_cbs.on_audio_started = [&](int stype, const AudioFormat& fmt) {
        audio.on_audio_started(stype, fmt);
        if (ui && stype == 100) ui->set_in_call(fmt.audio_type == "telephony");
        if (media_panel && (stype == 100 || stype == 102) && fmt.audio_type == "media") {
            media_panel->on_media_audio_started();
        }
    };
    ap_cbs.on_audio_payload = [&](int stype, const AudioFormat& fmt, const uint8_t* data, size_t len) {
        audio.on_audio_payload(stype, fmt, data, len);
    };
    ap_cbs.on_audio_stopped = [&](int stype) {
        audio.on_audio_stopped(stype);
        if (ui && stype == 100) ui->set_in_call(false);
    };
    ap_cbs.on_mic_started = [&](const MicUplinkConfig& cfg) {
        audio.start_mic(cfg);
    };
    ap_cbs.on_mic_stopped = [&]() {
        audio.stop_mic();
    };

    ap_cbs.on_host_ui = [&]() {
        if (!ui) return;
        LOGI(kTag, "settings opened from the CarPlay home screen");
        ui->open_panel();
        touch_router->ui_opened();
    };

    SessionHub hub(std::move(ap_cbs));
    hub_ptr = &hub;
    AirPlayServer airplay(lwip, mfi, hap_store, ap_cfg, hub.callbacks_for(LinkKind::Wired));
    hub.attach(LinkKind::Wired, &airplay);

    // Wire cross-module callbacks
    audio.set_mic_callback([&](const Ip6Endpoint& dst, Bytes pkt) { hub.send_mic_packet(dst, std::move(pkt)); });
    if (media_panel) media_panel->set_callback([&](HidMediaKey key) { hub.send_media_key(key); });

    // Wireless CarPlay, on its own thread; does nothing while the setting is off or the cable is in use.
    {
        WirelessLink::Params wp;
        wp.state_dir = state_dir;
        wp.bt_mac = wireless_bt_mac;
        wp.bt_overlay_script = bt_overlay_script;
        WirelessLink::Hooks wh;
        wh.permit = [&]() { return arbiter.wireless(now_ms()); };
        wh.display = [&]() {
            std::lock_guard<std::mutex> lk(settings_mu);
            wireless_fps.store(settings.fps);
            return WirelessLink::Display{display_size_mm(settings.size_level), settings.fps, settings.hevc};
        };
        wh.session = hub.callbacks_for(LinkKind::Wireless);
        wh.on_server = [&](AirPlayServer* server) {
            hub.attach(LinkKind::Wireless, server);
            // A session starts in the card layout; a window that is already maximized must say so.
            if (!server || !renderer) return;
            const int area = renderer->live_state().active_view_area;
            if (area != ap_cfg.initial_view_area) server->send_view_area(area);
        };
        wh.on_status = [&](const WirelessStatus& st) {
            if (!ui) return;
            ui->set_wireless(st);
            refresh_phones();
        };
        wh.on_pairing_done = [&](bool added) {
            refresh_phones();
            if (ui) ui->show_notice(added ? "手机已添加，正在连接" : "没有手机完成配对，可以再试一次");
        };
        // A phone that is only being charged may play music as well.
        wh.on_now_playing = [&](const NowPlayingInfo& np) {
            if (media_panel && session_link.load() == LinkKind::Wireless) media_panel->update_now_playing(np);
        };
        wh.on_artwork = [&](const Bytes& jpg) {
            if (media_panel && session_link.load() == LinkKind::Wireless) media_panel->update_artwork(jpg);
        };
        wireless = std::make_unique<WirelessLink>(mfi, hap_store, ap_cfg, std::move(wp), std::move(wh));
    }
    refresh_phones();

    if (!headless && renderer) {
        decoder.set_callbacks(
            show_frame,
            [&]() { hub.send_force_keyframe(); });
        renderer->set_callbacks(
            [&](int area_idx) { hub.send_view_area(area_idx); },
            [&](bool visible) {
                if (visible && session_link.load() != LinkKind::None) hub.send_force_keyframe();
                if (visible) wireless->call_now();
                if (!visible) ui->close_panel();
            });
        touch_router = std::make_unique<TouchRouter>(
            [&]() { return ui->wants_touch(); },
            [&](const std::vector<HidTouchContact>& contacts) { hub.send_touch(contacts); },
            [&](const std::vector<HidTouchContact>& contacts) { ui->on_touch(contacts); });
        touch = std::make_unique<TouchInput>(touch_dev, *renderer,
            [&](const std::vector<HidTouchContact>& contacts) { touch_router->route(contacts); });
        touch->start();
    }

    // 7. Apple USBMUX + Lockdown + iAP2 control session (per USB attachment)
    PhoneLink phone_link(mfi, [&](const uint8_t* data, size_t len) {
        return usb.send_mux_packet(data, len);
    });
    phone_link.set_callbacks(
        [&](LinkPhase p) {
            arbiter.cable_phase(p, now_ms());
            if (ui) ui->set_phase(p);
        },
        [&](const NowPlayingInfo& np) {
            if (media_panel && session_link.load() != LinkKind::Wireless) media_panel->update_now_playing(np);
        },
        [&](const Bytes& jpg) {
            if (media_panel && session_link.load() != LinkKind::Wireless) media_panel->update_artwork(jpg);
        });

    usb.set_callbacks(
        // on_ready (runs on USB/lwIP thread)
        [&](const UsbDeviceInfo& info) {
            phone_link.stop();
            arbiter.cable_attached(now_ms()); // from here on a wireless session winds up

            lwip.bring_up(info.ncm_mac);
            airplay.update_device_id(info.ncm_mac_str);
            Settings now_settings;
            {
                std::lock_guard<std::mutex> lk(settings_mu);
                now_settings = settings;
            }
            wired_fps.store(now_settings.fps);
            airplay.configure_display(display_size_mm(now_settings.size_level), now_settings.fps, now_settings.hevc);
            airplay.start_listening();
            // A session starts in the card layout; a window that is already maximized must say so.
            if (renderer) {
                const int area = renderer->live_state().active_view_area;
                if (area != ap_cfg.initial_view_area) airplay.send_view_area(area);
            }
            if (ui) {
                {
                    std::lock_guard<std::mutex> lk(phone_mu);
                    cable_phone_id = lockdown_phone_id(info.serial);
                }
                refresh_phones();
                ui->set_phase(LinkPhase::Connecting);
            }

            PhoneLink::Params params;
            params.pairings_dir = pairings_dir;
            params.ipv6_address = lwip.local_ipv6();
            params.airplay_port = ap_cfg.port;
            params.airplay_pubkey_hex = hap_store.identity().public_key_hex();
            params.airplay_source_version = ap_cfg.source_version;
            params.carplay_active = [&]() { return airplay.is_session_active(); };
            // A phone still in a wireless session may ignore the cable's invitation.
            params.before_start = [&]() {
                if (!wireless->wait_closed(5000)) LOGW(kTag, "the wireless session is still not closed");
            };
            phone_link.start(info, std::move(params));
        },
        // on_disconnect (runs on USB/lwIP thread)
        [&](const std::string& reason) {
            LOGI(kTag, "USB disconnected (%s); tearing down AirPlay + lwIP + iAP2", reason.c_str());
            airplay.stop_listening();
            lwip.bring_down();
            phone_link.cancel();
            arbiter.cable_detached(now_ms());
            if (ui) {
                {
                    std::lock_guard<std::mutex> lk(phone_mu);
                    cable_phone_id.clear();
                }
                refresh_phones();
                ui->set_phase(LinkPhase::WaitingUsb);
            }
            // Not when it was only charging next to a wireless session: that one goes on.
            if (session_link.load() != LinkKind::Wireless) {
                if (media_panel) media_panel->clear();
                video_live.store(false);
                if (renderer) renderer->clear_video();
            }
        },
        // on_ncm_rx (runs on USB/lwIP thread)
        [&](const uint8_t* frame, size_t len) {
            lwip.input_ethernet(frame, len);
        },
        // on_mux_rx (runs on USB/lwIP thread)
        [&](const uint8_t* data, size_t len) { phone_link.on_usb_rx(data, len); },
        // on_tick (runs on USB/lwIP thread every <=5ms)
        [&]() {
            lwip.poll();
            airplay.poll_timers(now_ms());
        });

    usb.start();

    wireless->start();

    LOGI(kTag, "carplayd running (press Ctrl-C or SIGTERM to stop cleanly)");

    while (!g_stop.load()) {
        ::usleep(100000);
    }

    LOGI(kTag, "Shutting down carplayd...");
    wireless->request_stop(); // winds up while the rest does; waited for last
    usb.stop();
    phone_link.stop();
    if (touch) touch->stop();
    hub.close(); // nothing may start sound or picture again
    if (renderer) renderer->stop();
    decoder.stop();
    audio.stop();
    wireless->stop();
    if (media_panel) media_panel->stop();
    LOGI(kTag, "carplayd exited cleanly");
    return 0;
}
