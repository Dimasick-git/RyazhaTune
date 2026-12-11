#include "gui_main.hpp"

#include "elm_overlayframe.hpp"
#include "elm_equalizer.hpp"
#include "elm_volume.hpp"
#include "gui_browser.hpp"
#include "gui_playlist.hpp"
#include "play_context.hpp"
#include "pm/pm.hpp"
#include "config/config.hpp"
#include "strings.hpp"
#include "overlay_i18n.hpp"

#include <tsl_utils.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>

// =============================================================================
// PlayerRightDest + browser return path globals
// =============================================================================

static PlayerRightDest g_player_right_dest   = PlayerRightDest::Settings;
static std::string     g_browser_return_cwd;
static std::string     g_browser_return_root;

// ---------------------------------------------------------------------------
// Volume mute-backup persistence
// Three integers (0-100), one per line: Music, Game, Game (default).
// ---------------------------------------------------------------------------
static constexpr const char* kVolBackupFile = "/config/RyazhTune/volume_backup.txt";

static void readVolBackups(u8 &music, u8 &game, u8 &game_def) {
    music = game = game_def = 100;
    FILE* f = fopen(kVolBackupFile, "r");
    if (!f) return;
    int m = 100, g = 100, gd = 100;
    fscanf(f, "%d\n%d\n%d", &m, &g, &gd);
    fclose(f);
    music    = static_cast<u8>(std::clamp(m,  0, 100));
    game     = static_cast<u8>(std::clamp(g,  0, 100));
    game_def = static_cast<u8>(std::clamp(gd, 0, 100));
}

static void writeVolBackups(u8 music, u8 game, u8 game_def) {
    FILE* f = fopen(kVolBackupFile, "w");
    if (!f) return;
    fprintf(f, "%d\n%d\n%d\n", static_cast<int>(music),
                                static_cast<int>(game),
                                static_cast<int>(game_def));
    fclose(f);
}

void setPlayerRightDest(PlayerRightDest dest) { g_player_right_dest = dest; }

void setBrowserReturnPath(const std::string& cwd, const std::string& root) {
    g_browser_return_cwd   = cwd;
    g_browser_return_root  = root;
}

// ---------------------------------------------------------------------------
// Tri-state focus action used by the "Title Focus" and "Custom Focus"
// cycling list items in SettingsGui.
//
//   Pass  — policy engine takes no action at title focus transitions
//           (music simply keeps doing whatever it was doing).
//   Play  — force music to play.
//   Pause — force music to pause.
//
// A KEY_A press cycles: Pass -> Play -> Pause -> Pass -> ...
//
// Storage is unchanged from the previous pair-of-toggles UI — each list
// item maps to two mutually-exclusive bool keys in config.ini — so
// existing user configs are fully backward compatible.
// ---------------------------------------------------------------------------
namespace {
    enum class FocusMode { Pass, Play, Pause };

    const char* focusLabel(FocusMode m) {
        switch (m) {
            case FocusMode::Play:  return i18n::t(i18n::Str::Play);
            case FocusMode::Pause: return i18n::t(i18n::Str::Pause);
            case FocusMode::Pass:
            default:               return i18n::t(i18n::Str::Pass);
        }
    }

    constexpr FocusMode focusNext(FocusMode m) {
        switch (m) {
            case FocusMode::Pass:  return FocusMode::Play;
            case FocusMode::Play:  return FocusMode::Pause;
            case FocusMode::Pause:
            default:               return FocusMode::Pass;
        }
    }

    struct LanguageOption {
        const char *code;
        const char *label;
    };

    constexpr LanguageOption kLanguages[] = {
        {"ru", "Русский"},
        {"en", "English"},
        {"zh-cn", "简体中文"},
        {"zh-tw", "繁體中文"},
        {"uk", "Українська"},
        {"pl", "Polski"},
        {"pt", "Português"},
        {"it", "Italiano"},
        {"nl", "Nederlands"},
        {"de", "Deutsch"},
        {"fr", "Français"},
        {"es", "Español"},
        {"ja", "日本語"},
        {"ko", "한국어"},
    };

    size_t currentLanguageIndex() {
        char language[8]{};
        config::get_language(language, sizeof(language));
        for (size_t i = 0; i < std::size(kLanguages); ++i) {
            if (std::strcmp(language, kLanguages[i].code) == 0 || (std::strcmp(language, "zh") == 0 && std::strcmp(kLanguages[i].code, "zh-cn") == 0))
                return i;
        }

        config::set_language(kLanguages[0].code);
        return 0;
    }

    TuneStartupPolicy toIpcStartupPolicy(const config::StartupPolicy& policy) {
        return {
            .auto_play_startup = static_cast<u8>(policy.auto_play_startup),
            .wait_for_home = static_cast<u8>(policy.wait_for_home),
            .pause_on_keyboard = static_cast<u8>(policy.pause_on_keyboard),
            .pause_on_controller_sync = static_cast<u8>(policy.pause_on_controller_sync),
            .pause_on_lockscreen = static_cast<u8>(policy.pause_on_lockscreen),
            .reserved = {0, 0, 0},
        };
    }

    void applyStartupPolicy(const config::StartupPolicy& policy) {
        // Save in the overlay process first, then give the identical snapshot
        // to the already-running sysmodule. This avoids the old stale-cache
        // behaviour where a visible toggle did not change active playback.
        config::set_startup_policy(policy);
        const TuneStartupPolicy wire = toIpcStartupPolicy(policy);
        if (R_FAILED(tuneSetStartupPolicy(&wire)) && tsl::notification) {
            tsl::notification->showNow(i18n::t(i18n::Str::GenericError));
        }
    }

    std::string sectionTitle(const char* title, const char* description) {
        return std::string(i18n::text(title)) + "  " + ult::DIVIDER_SYMBOL + "  "
             + i18n::text(description);
    }

    struct EqualizerPreset {
        const char* key;
        std::array<s8, TUNE_EQUALIZER_BAND_COUNT> gains;
    };

    constexpr std::array<EqualizerPreset, 5> kEqualizerPresets = {{
        {"Flat",   { 0,  0,  0,  0,  0}},
        {"Bass",   { 6,  3,  0, -1,  1}},
        {"Vocal",  {-2,  0,  3,  4,  2}},
        {"Rock",   { 4,  2, -1,  3,  4}},
        {"Bright", {-1,  0,  1,  3,  6}},
    }};

    std::array<std::string, TUNE_EQUALIZER_BAND_COUNT> equalizerBandLabels() {
        return {i18n::text("100 Hz"), i18n::text("300 Hz"), i18n::text("1 kHz"),
                i18n::text("3 kHz"), i18n::text("10 kHz")};
    }

    const char* equalizerTargetLabel(u8 target) {
        return target == TUNE_EQUALIZER_TARGET_SYSTEM
            ? i18n::text("Game/System")
            : i18n::t(i18n::Str::Music);
    }

    std::size_t detectEqualizerPreset(const TuneEqualizerSettings& settings) {
        for (std::size_t preset = 0; preset < kEqualizerPresets.size(); ++preset) {
            bool matches = true;
            for (std::size_t band = 0; band < TUNE_EQUALIZER_BAND_COUNT; ++band) {
                if (settings.gains_db[band] != kEqualizerPresets[preset].gains[band]) {
                    matches = false;
                    break;
                }
            }
            if (matches)
                return preset;
        }
        return kEqualizerPresets.size();
    }

}

// ---------------------------------------------------------------------------
// Deferred SettingsGui rebuild — set by the "Default Focus" toggle listener
// and consumed at the top of SettingsGui::update() on the next frame.
//
// We CANNOT call tsl::swapTo from inside a setStateChangedListener because
// swapTo immediately destroys the current GUI (and therefore the element
// whose onClick is still on the call stack), causing a use-after-free on the
// triggerClickAnimation() and Element::onClick() calls that follow the
// listener invocation.  Deferring to update() lets the full input chain
// unwind safely before the rebuild fires.
// ---------------------------------------------------------------------------
static bool        s_settings_rebuild_pending = false;
static std::string s_settings_rebuild_jump;
static bool        s_equalizer_state_changed = false;

void requestDeferredSettingsRebuild(std::string jumpTo) {
    s_settings_rebuild_pending = true;
    s_settings_rebuild_jump    = std::move(jumpTo);
}

/** Set when the user picks a new language; SettingsGui::update rebuilds the list. */
static bool s_settings_locale_rebuild = false;

// ---------------------------------------------------------------------------
// Return to the exact browser directory the user was in.
// The stack is always [SettingsGui, BrowserGui] — one changeTo is enough.
// Pressing B inside BrowserGui swaps to the parent directory, so the full
// tree is navigable without ever growing the stack beyond depth 2.
// ---------------------------------------------------------------------------
static void pushBrowserStack() {
    tsl::changeTo<BrowserGui>(
        g_browser_return_cwd, /*focus_name=*/"",
        g_browser_return_root, /*on_count_changed=*/nullptr);
}

// =============================================================================
// MainGui  (Page 0 — Player)
// =============================================================================

MainGui::MainGui() {
    i18n::syncFromConfig();
    // Initialise play context once on overlay open.
    // Loads persisted state from /config/RyazhTune/ and snapshots IPC on first run.
    play_ctx::init();

    m_status_bar = new StatusBar();
}

MainGui::~MainGui() {
    // m_list cascade-deletes all its children, including m_status_bar.
    // m_frame is owned by Tesla — do NOT delete here.
    delete m_list;
}

// ---------------------------------------------------------------------------
tsl::elm::Element* MainGui::createUI() {
    i18n::syncFromConfig();
    m_right_label = (g_player_right_dest == PlayerRightDest::Playlist) ? i18n::t(i18n::Str::Playlist)
                  : (g_player_right_dest == PlayerRightDest::Browse)   ? i18n::t(i18n::Str::Browse)
                  : i18n::t(i18n::Str::Settings);
    m_frame = new SysTuneOverlayFrame(/*pageLeft=*/"", m_right_label);
    m_frame->setBackgroundDrawer([status = m_status_bar](tsl::gfx::Renderer *renderer) {
        return status->drawAlbumBackground(renderer);
    });

    m_list = new tsl::elm::List();
    m_list->addItem(m_status_bar, StatusBar::preferredHeight(tsl::cfg::FramebufferWidth - 85));

    m_status_bar->setPageRightCallback([] {
        g_player_r_held.store(false, std::memory_order_release);
        if (g_player_right_dest == PlayerRightDest::Playlist) {
            /* swapTo replaces MainGui with SettingsGui, then changeTo stacks
               PlaylistGui on top: [SettingsGui, PlaylistGui].
               B on Playlist → [SettingsGui] → B closes. */
            play_ctx::poll();
            tsl::swapTo<SettingsGui>();
            tsl::changeTo<PlaylistGui>(nullptr);
        } else if (g_player_right_dest == PlayerRightDest::Browse) {
            /* Return to the exact directory the user was browsing, not the
               currently-playing folder. */
            play_ctx::poll();
            tsl::swapTo<SettingsGui>();
            pushBrowserStack();
        } else {
            tsl::swapTo<SettingsGui>();
        }
        triggerNavigationFeedback();
    });

    // Pre-warm before the first draw so m_playing and m_percentage are already
    // correct on frame 0 — prevents the 0:00 flicker when swapping back from Settings.
    m_status_bar->update();

    m_frame->setContent(m_list);
    return m_frame;
}

// ---------------------------------------------------------------------------
void MainGui::update() {
    i18n::syncFromConfig();
    static bool s_whats_new_shown = false;
    if (!s_whats_new_shown) {
        s_whats_new_shown = true;
        maybeShowOverlayWhatsNew();
    }
    //static u8 tick = 0;
    //if ((tick % 15) == 0)
    m_status_bar->update();
    //if ((tick % 15) == 8)   // stagger from status_bar: fires midway between its updates
    play_ctx::poll();
    //++tick;

    // Detect shuffle mode changes and immediately resync g_saved to the
    // service's new queue order (the IPC call is synchronous so by the time
    // CycleShuffle() returns, the service has already reshuffled the queue).
    // Without this, g_saved stays in the pre-shuffle order until the user
    // opens PlaylistGui, causing index-based operations to use wrong positions.
    if (play_ctx::source() == play_ctx::Source::Playlist) {
        static TuneShuffleMode s_last_shuffle = TuneShuffleMode_Off;
        TuneShuffleMode cur = TuneShuffleMode_Off;
        //if ((tick % 15) == 1) {  // stagger slightly from status_bar update
        tuneGetShuffleMode(&cur);
        if (cur != s_last_shuffle) {
            s_last_shuffle = cur;
            play_ctx::resyncFromIPC();
        }
        //}
    }

    const std::string newLabel =
        (g_player_right_dest == PlayerRightDest::Playlist) ? i18n::t(i18n::Str::Playlist) :
        (g_player_right_dest == PlayerRightDest::Browse)   ? i18n::t(i18n::Str::Browse)   : i18n::t(i18n::Str::Settings);
    if (newLabel != m_right_label) {
        m_right_label = newLabel;
        if (m_frame) m_frame->setPageNames("", m_right_label);
    }
}

// ---------------------------------------------------------------------------
bool MainGui::handleInput(u64 keysDown, u64 keysHeld, const HidTouchState &touchPos,
                          HidAnalogStickState joyStickPosLeft,
                          HidAnalogStickState joyStickPosRight) {

    if (m_status_bar->hasFocus())
        m_status_bar->onHeld(keysHeld);
    else
        g_player_r_held.store(false, std::memory_order_release);

    if (ult::simulatedNextPage.exchange(false, std::memory_order_acq_rel)) {
        g_player_r_held.store(false, std::memory_order_release);
        if (g_player_right_dest == PlayerRightDest::Playlist) {
            play_ctx::poll();
            tsl::swapTo<SettingsGui>();
            tsl::changeTo<PlaylistGui>(nullptr);
        } else if (g_player_right_dest == PlayerRightDest::Browse) {
            play_ctx::poll();
            tsl::swapTo<SettingsGui>();
            pushBrowserStack();
        } else {
            tsl::swapTo<SettingsGui>();
        }
        triggerNavigationFeedback();
        return true;
    }

    if (SysTuneGui::handleInput(keysDown, keysHeld, touchPos, joyStickPosLeft, joyStickPosRight))
        return true;

    /* KEY_R + RIGHT/LEFT while status bar is focused: bypass cursor movement
       and navigate pages directly — same destinations as normal page nav. */
    if (m_status_bar->hasFocus() && (keysHeld & KEY_R)) {
        if ((keysDown & KEY_RIGHT) && !(keysHeld & ~KEY_RIGHT & ~KEY_R & ALL_KEYS_MASK)) {
            g_player_r_held.store(false, std::memory_order_release);
            if (g_player_right_dest == PlayerRightDest::Playlist) {
                play_ctx::poll();
                tsl::swapTo<SettingsGui>();
                tsl::changeTo<PlaylistGui>(nullptr);
            } else if (g_player_right_dest == PlayerRightDest::Browse) {
                play_ctx::poll();
                tsl::swapTo<SettingsGui>();
                pushBrowserStack();
            } else {
                tsl::swapTo<SettingsGui>();
            }
            triggerNavigationFeedback();
            return true;
        }
    }

    if ((keysDown & KEY_RIGHT)
        && !(keysHeld & ~KEY_RIGHT & ALL_KEYS_MASK)
        && !m_status_bar->hasFocus()
        && !(ult::onTrackBar.load(std::memory_order_acquire)
             && (ult::unlockedSlide.load(std::memory_order_acquire) || ult::allowSlide.load(std::memory_order_acquire))
             && !(keysHeld & KEY_R))) {
        g_player_r_held.store(false, std::memory_order_release);
        if (g_player_right_dest == PlayerRightDest::Playlist) {
            play_ctx::poll();
            tsl::swapTo<SettingsGui>();
            tsl::changeTo<PlaylistGui>(nullptr);
        } else if (g_player_right_dest == PlayerRightDest::Browse) {
            play_ctx::poll();
            tsl::swapTo<SettingsGui>();
            pushBrowserStack();
        } else {
            tsl::swapTo<SettingsGui>();
        }
        triggerNavigationFeedback();
        return true;
    }

    return false;
}

// =============================================================================
// SettingsGui  (Page 1 — Settings)
// =============================================================================

LanguageGui::~LanguageGui() {
    delete m_list;
}

tsl::elm::Element* LanguageGui::createUI() {
    i18n::syncFromConfig();
    m_frame = new SysTuneOverlayFrame(/*pageLeft=*/i18n::t(i18n::Str::Settings), /*pageRight=*/"");
    m_list = new tsl::elm::List();

    m_list->addItem(new tsl::elm::CompactCategoryHeader(
        sectionTitle("Language", "Changes apply instantly")));

    const size_t selected = currentLanguageIndex();
    for (size_t i = 0; i < std::size(kLanguages); ++i) {
        // Always show the native endonym (e.g. "简体中文", "Deutsch") — never
        // translate it through the cache so the list stays language-neutral.
        const bool is_selected = (i == selected);
        const std::string lang_label = std::string(is_selected ? "● " : "  ") + kLanguages[i].label;
        // Keep the status in the right column so the list reads as two columns:
        // language name on the left, selected state on the right.
        auto *item = new tsl::elm::CompactListItem(
            lang_label, is_selected ? i18n::t(i18n::Str::Selected) : "");

        item->setClickListener([i](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                config::set_language(kLanguages[i].code);
                reloadRyazhTuneTranslations();
                i18n::syncFromConfig();
                const std::string body =
                    std::string(i18n::t(i18n::Str::LanguageAppliedBody)) + "\n\n" +
                    kLanguages[i].label;
                if (tsl::notification)
                    tsl::notification->showNow(body.c_str(), 24, i18n::t(i18n::Str::Language), 3200, false);
                triggerNavigationFeedback();
                s_settings_locale_rebuild = true;
                tsl::goBack();
                return true;
            }
            return false;
        });
        m_list->addItem(item);
    }

    m_frame->setContent(m_list);
    // Jump to the currently selected language row
    m_list->jumpToItem(std::string("● ") + kLanguages[selected].label);
    return m_frame;
}

bool LanguageGui::handleInput(u64 keysDown, u64 keysHeld, const HidTouchState &touchPos,
                              HidAnalogStickState joyStickPosLeft,
                              HidAnalogStickState joyStickPosRight) {
    return SysTuneGui::handleInput(keysDown, keysHeld, touchPos,
                                   joyStickPosLeft, joyStickPosRight);
}

// =============================================================================
// StartupSettingsGui
// =============================================================================

StartupSettingsGui::~StartupSettingsGui() {
    delete m_list;
}

tsl::elm::Element* StartupSettingsGui::createUI() {
    i18n::syncFromConfig();
    m_frame = new SysTuneOverlayFrame(i18n::t(i18n::Str::Settings),
                                      i18n::t(i18n::Str::StartupSettings));
    m_list = new tsl::elm::List();
    m_list->addItem(new tsl::elm::CompactCategoryHeader(
        sectionTitle("Startup", "System events")));

    const config::StartupPolicy initial = config::get_startup_policy();

    auto *auto_play = new tsl::elm::CompactToggleListItem(
        i18n::t(i18n::Str::AutoPlayStartup), initial.auto_play_startup,
        i18n::t(i18n::Str::On), i18n::t(i18n::Str::Off));
    auto_play->setStateChangedListener([](bool value) {
        auto policy = config::get_startup_policy();
        policy.auto_play_startup = value;
        applyStartupPolicy(policy);
    });
    m_list->addItem(auto_play);

    auto *wait_home = new tsl::elm::CompactToggleListItem(
        i18n::t(i18n::Str::WaitForHome), initial.wait_for_home,
        i18n::t(i18n::Str::On), i18n::t(i18n::Str::Off));
    wait_home->setStateChangedListener([](bool value) {
        auto policy = config::get_startup_policy();
        policy.wait_for_home = value;
        applyStartupPolicy(policy);
    });
    m_list->addItem(wait_home);

    auto *keyboard = new tsl::elm::CompactToggleListItem(
        i18n::t(i18n::Str::PauseOnKeyboard), initial.pause_on_keyboard,
        i18n::t(i18n::Str::On), i18n::t(i18n::Str::Off));
    keyboard->setStateChangedListener([](bool value) {
        auto policy = config::get_startup_policy();
        policy.pause_on_keyboard = value;
        applyStartupPolicy(policy);
    });
    m_list->addItem(keyboard);

    auto *controller_sync = new tsl::elm::CompactToggleListItem(
        i18n::t(i18n::Str::PauseOnControllerSync), initial.pause_on_controller_sync,
        i18n::t(i18n::Str::On), i18n::t(i18n::Str::Off));
    controller_sync->setStateChangedListener([](bool value) {
        auto policy = config::get_startup_policy();
        policy.pause_on_controller_sync = value;
        applyStartupPolicy(policy);
    });
    m_list->addItem(controller_sync);

    auto *lockscreen = new tsl::elm::CompactToggleListItem(
        i18n::t(i18n::Str::PauseOnLockscreen), initial.pause_on_lockscreen,
        i18n::t(i18n::Str::On), i18n::t(i18n::Str::Off));
    lockscreen->setStateChangedListener([](bool value) {
        auto policy = config::get_startup_policy();
        policy.pause_on_lockscreen = value;
        applyStartupPolicy(policy);
    });
    m_list->addItem(lockscreen);

    auto *remove_startup = new tsl::elm::CompactListItem(i18n::t(i18n::Str::RemoveStartup));
    remove_startup->setClickListener([](u64 keys) -> bool {
        if (!(keys & HidNpadButton_A))
            return false;
        char path[512]{};
        if (config::get_load_path(path, sizeof(path))) {
            config::set_load_path("");
            const char *name = path;
            if (const char *separator = std::strrchr(path, '/'))
                name = separator + 1;
            if (tsl::notification)
                tsl::notification->showNow(name, 26, i18n::t(i18n::Str::StartupPathRemoved), 2500, false);
        } else if (tsl::notification) {
            tsl::notification->showNow(i18n::t(i18n::Str::NoStartupPath));
        }
        return true;
    });
    m_list->addItem(remove_startup);

    m_frame->setContent(m_list);
    return m_frame;
}

bool StartupSettingsGui::handleInput(u64 keysDown, u64 keysHeld, const HidTouchState &touchPos,
                                     HidAnalogStickState joyStickPosLeft,
                                     HidAnalogStickState joyStickPosRight) {
    return SysTuneGui::handleInput(keysDown, keysHeld, touchPos,
                                   joyStickPosLeft, joyStickPosRight);
}

// =============================================================================
// EqualizerGui
// =============================================================================

EqualizerGui::~EqualizerGui() {
    blockShoulderJump.store(false, std::memory_order_release);
    delete m_list;
}

bool EqualizerGui::applySettings(const TuneEqualizerSettings& next) {
    if (R_FAILED(tuneSetEqualizerSettings(&next))) {
        if (tsl::notification)
            tsl::notification->showNow(i18n::t(i18n::Str::GenericError));
        return false;
    }
    const bool enabledChanged = m_settings.enabled != next.enabled;
    m_settings = next;
    if (enabledChanged) {
        m_enable_toggle->setState(m_settings.enabled != 0);
        m_tuner->setProcessingEnabled(m_settings.enabled != 0);
    }
    s_equalizer_state_changed = true;
    return true;
}

void EqualizerGui::refreshPresetLabel() {
    if (!m_preset_item)
        return;
    const std::size_t preset = detectEqualizerPreset(m_settings);
    if (preset < kEqualizerPresets.size()) {
        m_preset_item->setValue(i18n::text(kEqualizerPresets[preset].key));
    } else {
        m_preset_item->setValue(i18n::text("Custom"));
    }
}

void EqualizerGui::refreshTargetLabel() {
    if (m_target_item)
        m_target_item->setValue(equalizerTargetLabel(m_settings.target));
}

void EqualizerGui::applyPreset(std::size_t index, bool enable) {
    if (index >= kEqualizerPresets.size())
        index = 0;

    TuneEqualizerSettings next = m_settings;
    if (enable)
        next.enabled = 1;
    const auto& gains = kEqualizerPresets[index].gains;
    std::copy(gains.begin(), gains.end(), next.gains_db);
    if (applySettings(next)) {
        m_tuner->setGains(gains);
        refreshPresetLabel();
    }
}

void EqualizerGui::setBandGain(std::size_t band, int gain) {
    if (band >= TUNE_EQUALIZER_BAND_COUNT)
        return;

    const s8 clamped = static_cast<s8>(std::clamp(
        gain, TUNE_EQUALIZER_MIN_GAIN_DB, TUNE_EQUALIZER_MAX_GAIN_DB));
    if (m_settings.gains_db[band] == clamped)
        return;

    TuneEqualizerSettings next = m_settings;
    next.enabled = 1;
    next.gains_db[band] = clamped;
    if (applySettings(next)) {
        m_tuner->setGain(band, clamped);
        refreshPresetLabel();
    }
}

tsl::elm::Element* EqualizerGui::createUI() {
    blockShoulderJump.store(false, std::memory_order_release);
    i18n::syncFromConfig();
    m_frame = new SysTuneOverlayFrame("", "", /*showLanguageShortcut=*/false);
    m_list = new tsl::elm::List();

    if (R_FAILED(tuneGetEqualizerSettings(&m_settings)))
        m_settings = config::get_equalizer_settings();

    m_list->addItem(new tsl::elm::CompactCategoryHeader(i18n::text("5-band EQ")));

    m_enable_toggle = new tsl::elm::CompactToggleListItem(
        i18n::text("Equalizer"), m_settings.enabled != 0,
        i18n::t(i18n::Str::On), i18n::t(i18n::Str::Off));
    m_enable_toggle->setStateChangedListener([this](bool enabled) {
        TuneEqualizerSettings next = m_settings;
        next.enabled = enabled ? 1 : 0;
        if (!applySettings(next))
            m_enable_toggle->setState(m_settings.enabled != 0);
    });
    m_list->addItem(m_enable_toggle);

    m_target_item = new tsl::elm::CompactListItem(
        i18n::text("Target"), equalizerTargetLabel(m_settings.target));
    m_target_item->setClickListener([this](u64 keys) -> bool {
        if (!(keys & HidNpadButton_A))
            return false;
        TuneEqualizerSettings next = m_settings;
        next.target = m_settings.target == TUNE_EQUALIZER_TARGET_SYSTEM
            ? TUNE_EQUALIZER_TARGET_MUSIC : TUNE_EQUALIZER_TARGET_SYSTEM;
        if (applySettings(next))
            refreshTargetLabel();
        return true;
    });
    m_list->addItem(m_target_item);

    m_preset_item = new tsl::elm::CompactListItem(i18n::text("Preset"));
    refreshPresetLabel();
    m_preset_item->setClickListener([this](u64 keys) -> bool {
        if (!(keys & HidNpadButton_A))
            return false;
        const std::size_t current = detectEqualizerPreset(m_settings);
        const std::size_t next = current < kEqualizerPresets.size()
                               ? (current + 1) % kEqualizerPresets.size() : 0;
        applyPreset(next, true);
        return true;
    });
    m_list->addItem(m_preset_item);

    std::array<s8, TUNE_EQUALIZER_BAND_COUNT> tunerGains{};
    std::copy(std::begin(m_settings.gains_db), std::end(m_settings.gains_db), tunerGains.begin());
    m_tuner = new EqualizerTuner(
        tunerGains, equalizerBandLabels(),
        [this](std::size_t band, s8 gain) { setBandGain(band, gain); });
    m_tuner->setProcessingEnabled(m_settings.enabled != 0);
    m_list->addItem(m_tuner, EqualizerTuner::Height);

    const std::string controls = i18n::text("A edit/B done · L/R band · ↑/↓ gain");
    constexpr std::string_view separator = " · ";
    const auto split = controls.find(separator);
    m_list->addItem(new tsl::elm::CustomDrawer(
        [first = controls.substr(0, split),
         second = split == std::string::npos ? std::string{} : controls.substr(split + separator.size())]
        (tsl::gfx::Renderer* renderer, s32 x, s32 y, s32 width, s32) {
            constexpr u32 font = 15;
            const auto color = tsl::gfx::Renderer::a(tsl::bottomTextColor);
            const auto drawLine = [&](const std::string& line, s32 baseline) {
                const s32 textWidth = renderer->getTextDimensions(line, false, font).first;
                renderer->drawString(line, false, x + std::max(7, (width - textWidth) / 2), baseline,
                                     font, color, width - 14);
            };
            drawLine(first, y + 17);
            if (!second.empty())
                drawLine(second, y + 35);
        }), 44);

    auto *reset = new tsl::elm::CompactListItem(
        i18n::text("Reset all"), "0 dB");
    reset->setClickListener([this](u64 keys) -> bool {
        if (!(keys & HidNpadButton_A))
            return false;
        applyPreset(0, false);
        return true;
    });
    m_list->addItem(reset);

    m_frame->setContent(m_list);
    return m_frame;
}

bool EqualizerGui::handleInput(u64 keysDown, u64 keysHeld, const HidTouchState &touchPos,
                               HidAnalogStickState joyStickPosLeft,
                               HidAnalogStickState joyStickPosRight) {
    const bool tunerFocused = m_tuner && m_tuner->hasFocus();
    blockShoulderJump.store(tunerFocused, std::memory_order_release);
    if (tunerFocused && m_tuner->handleTuningInput(keysDown, keysHeld))
        return true;

    // LEFT/RIGHT do not tune a vertical fader. Keep them local so LEFT cannot
    // become an accidental page-back action. B remains the predictable way
    // to leave this page.
    if (keysDown & (KEY_LEFT | KEY_RIGHT))
        return true;

    if (SysTuneGui::handleInput(keysDown, keysHeld, touchPos, joyStickPosLeft, joyStickPosRight))
        return true;
    return false;
}

// =============================================================================

SettingsGui::~SettingsGui() {
    delete m_list;
}

// ---------------------------------------------------------------------------
void SettingsGui::refreshPlaylistCount(u32 count) {
    if (!m_queue_button) return;
    m_last_count = count;
    /* Don't clobber the INPROGRESS_SYMBOL that update() manages. */
    const bool playlistActive = (play_ctx::source() == play_ctx::Source::Playlist)
                              && (play_ctx::currentPath()[0] != '\0');
    if (!playlistActive)
        m_queue_button->setValue(i18n::trackCountLabel(count));
}

// ---------------------------------------------------------------------------
tsl::elm::Element* SettingsGui::createUI() {
    i18n::syncFromConfig();
    m_frame = new SysTuneOverlayFrame(/*pageLeft=*/i18n::t(i18n::Str::Player), /*pageRight=*/"");

    u64 pid{}, tid{};
    pm::getCurrentPidTid(&pid, &tid);
    m_tid      = tid;
    m_last_tid = tid; // in sync from the start so update() only fires on changes

    // Format a title ID as a hex string for use as a label.
    auto tidLabel = [](u64 t) -> std::string {
        char buf[19];
        std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(t));
        return buf;
    };

    m_list = new tsl::elm::List();

    // ---- Music Selection ----
    m_list->addItem(new tsl::elm::CompactCategoryHeader(
        sectionTitle("Music Library", "Choose source")));

    /* Snapshot play_ctx state once so both buttons get the right initial value
       on frame 0, before any update() tick fires. */
    const bool init_inPlaylist = (play_ctx::source() == play_ctx::Source::Playlist);
    const bool init_inFolder   = (play_ctx::source() == play_ctx::Source::Folder);
    const bool init_hasTrack   = (play_ctx::currentPath()[0] != '\0');

    {
        const u32 count = play_ctx::savedPlaylistSize();
        m_last_count    = count;
        const std::string queueVal = (init_inPlaylist && init_hasTrack)
            ? ult::INPROGRESS_SYMBOL
            : i18n::trackCountLabel(count);
        m_queue_button = new tsl::elm::CompactListItem(play_ctx::activePlaylistLabel(), queueVal);
    }

    m_queue_button->setClickListener([this](u64 keys) -> bool {
        if (keys & HidNpadButton_A) {
            //tsl::shiftItemFocus(m_queue_button);
            tsl::changeTo<PlaylistGui>([this](u32 count) {
                refreshPlaylistCount(count);
            });
            return true;
        }
        return false;
    });
    m_list->addItem(m_queue_button);

    const std::string browseVal = (init_inFolder && init_hasTrack)
        ? ult::INPROGRESS_SYMBOL : ult::DROPDOWN_SYMBOL;
    auto browser_button = new tsl::elm::CompactListItem(i18n::t(i18n::Str::Browse), browseVal);
    m_browser_button = browser_button;
    browser_button->setClickListener([this, browser_button](u64 keys) -> bool {
        if (keys & HidNpadButton_A) {
            //tsl::shiftItemFocus(browser_button);
            tsl::changeTo<BrowserGui>("", "", "", [this](u32 count) {
                refreshPlaylistCount(count);
            });
            return true;
        }
        return false;
    });
    m_list->addItem(browser_button);

    // ---- Volume ----
    m_list->addItem(new tsl::elm::CompactCategoryHeader(
        std::string(i18n::t(i18n::Str::Volume)) + " " + ult::DIVIDER_SYMBOL + " \uE13C " + i18n::t(i18n::Str::ToggleMute)));

    float tune_volume = 1.f, title_volume = 1.f, default_title_volume = 1.f;
    tuneGetVolume(&tune_volume);
    tuneGetTitleVolume(&title_volume);
    tuneGetDefaultTitleVolume(&default_title_volume);

    // Load persisted pre-mute backups so Y-toggle survives overlay reopen.
    readVolBackups(m_music_vol_backup, m_game_vol_backup, m_game_default_vol_backup);

    // Initialise current-vol tracking from actual IPC values.
    m_music_vol        = static_cast<u8>(std::clamp(static_cast<int>(tune_volume          * 100.f + 0.5f), 0, 100));
    m_game_vol         = static_cast<u8>(std::clamp(static_cast<int>(title_volume         * 100.f + 0.5f), 0, 100));
    m_game_default_vol = static_cast<u8>(std::clamp(static_cast<int>(default_title_volume * 100.f + 0.5f), 0, 100));

    // Helper: same mute-toggle logic as the Y-key handler, usable from icon taps.
    // Captures SettingsGui members by pointer so the lambda stays copyable.
    auto makeMuteTap = [this](VolumeTrackBar** sliderPtr, u8* vol, u8* backup,
                               std::function<void(u8)> applyFn) -> std::function<void()> {
        return [this, sliderPtr, vol, backup, applyFn]() {
            auto* slider = *sliderPtr;
            if (!slider) return;
            if (*vol > 0) {
                *backup = *vol;
                *vol    = 0;
            } else {
                *vol = (*backup > 0) ? *backup : static_cast<u8>(100);
            }
            slider->setProgress(*vol);
            applyFn(*vol);
            writeVolBackups(m_music_vol_backup, m_game_vol_backup, m_game_default_vol_backup);
        };
    };

    auto tune_volume_slider = new VolumeTrackBar("\uE13C", false, false, true, i18n::t(i18n::Str::Music), "%", false);
    tune_volume_slider->setProgress(tune_volume * 100);
    tune_volume_slider->setValueChangedListener([this](u8 value) {
        m_music_vol = value;
        tuneSetVolume(float(value) / 100.f);
    });
    m_music_slider = tune_volume_slider;
    tune_volume_slider->setIconTapCallback(makeMuteTap(
        &m_music_slider, &m_music_vol, &m_music_vol_backup,
        [](u8 v) { tuneSetVolume(float(v) / 100.f); }));
    m_list->addItem(tune_volume_slider);
    
    if (tid && pid) {
        auto title_volume_slider = new VolumeTrackBar("\uE13C", false, false, true, i18n::t(i18n::Str::Game), "%", false);
        title_volume_slider->setProgress(title_volume * 100);
        title_volume_slider->setValueChangedListener([this](u8 value) {
            m_game_vol = value;
            const float v = float(value) / 100.f;
            tuneSetTitleVolume(v);
            config::set_title_volume(m_tid, v);
        });
        m_game_slider = title_volume_slider;
        title_volume_slider->setIconTapCallback(makeMuteTap(
            &m_game_slider, &m_game_vol, &m_game_vol_backup,
            [this](u8 v) {
                const float fv = float(v) / 100.f;
                tuneSetTitleVolume(fv);
                config::set_title_volume(m_tid, fv);
            }));
        m_list->addItem(title_volume_slider);
    }

    // ---- Sound shaping ----
    m_list->addItem(new tsl::elm::CompactCategoryHeader(
        sectionTitle("Sound", "Live processing")));
    TuneEqualizerSettings equalizer_state{};
    const bool equalizer_enabled =
        R_SUCCEEDED(tuneGetEqualizerSettings(&equalizer_state)) && equalizer_state.enabled;
    auto *equalizer_item = new tsl::elm::CompactListItem(
        i18n::text("5-band EQ"),
        equalizer_enabled ? equalizerTargetLabel(equalizer_state.target)
                          : i18n::t(i18n::Str::Off));
    equalizer_item->setValue(
        equalizer_enabled ? equalizerTargetLabel(equalizer_state.target)
                          : i18n::t(i18n::Str::Off),
        !equalizer_enabled);
    m_equalizer_button = equalizer_item;
    equalizer_item->setClickListener([](u64 keys) -> bool {
        if (keys & HidNpadButton_A) {
            tsl::changeTo<EqualizerGui>();
            return true;
        }
        return false;
    });
    m_list->addItem(equalizer_item);
    

    // ---- Auto Play ----
    // The HOME menu is a peculiar "title":
    //   - It has no per-game volume to tune, so "Preset Volume" is a no-op.
    //   - Its tid is a well-known constant rather than meaningful per-game info,
    //     so the "Title ID" header is noise.
    //   - Default Focus / Custom Focus are irrelevant at HOME because HOME
    //     always has an explicit per-title entry (set via the dedicated
    //     "Pause On Home" toggle added below).
    // Hide those widgets when the current tid is HOME.
    constexpr u64 kHomeScreenTid = 0x0100000000001000ULL;
    const bool at_home = (tid == kHomeScreenTid);

    if (!at_home) {
        auto* defaultTitleCategoryHeader = new tsl::elm::CompactCategoryHeader(
            sectionTitle("Current game", "Per-title controls"));
        defaultTitleCategoryHeader->setValue(tidLabel(tid), tsl::onTextColor);
        m_list->addItem(defaultTitleCategoryHeader);

        auto default_title_volume_slider = new VolumeTrackBar("\uE13C", false, false, true, i18n::t(i18n::Str::PresetVolume), "%", false);
        {
            float per_title_vol = 1.f;
            tuneGetDefaultTitleVolume(&per_title_vol);
            if (tid) per_title_vol = config::get_title_volume(tid);
            default_title_volume_slider->setProgress(static_cast<u8>(std::clamp(per_title_vol * 100.f + 0.5f, 0.f, 100.f)));
            m_game_default_vol = default_title_volume_slider->getProgress();
        }
        default_title_volume_slider->setValueChangedListener([this](u8 value) {
            m_game_default_vol = value;
            const float fv = float(value) / 100.f;
            // Preset Volume is the global fallback for titles without an override.
            // Do not write the current title's per-title exception here: that would
            // make the preset slider silently stop being a preset for this title.
            tuneSetDefaultTitleVolume(fv);
        });
        m_game_default_slider = default_title_volume_slider;
        default_title_volume_slider->setIconTapCallback(makeMuteTap(
            &m_game_default_slider, &m_game_default_vol, &m_game_default_vol_backup,
            [this](u8 v) {
                const float fv = float(v) / 100.f;
                // Keep this action global as well; it changes the fallback only.
                tuneSetDefaultTitleVolume(fv);
            }));
        m_list->addItem(default_title_volume_slider);

        // ---- Per-title start-up policy ----
        //
        // Two widgets work together:
        //
        //   Default Focus  (toggle) — when ON (the factory default), this
        //                             title defers to the global "Title
        //                             Focus" setting in Miscellaneous.
        //                             Turn it OFF to expose the per-title
        //                             "Custom Focus" override below.
        //
        //   Custom Focus  (tri-state cycle: Pass / Play / Pause) — only
        //                             shown when Default Focus is OFF.
        //                             Each KEY_A press cycles the state.
        //                             Storage:
        //
        //                               Pass  -> both keys absent
        //                               Play  -> title_enabled(tid) = true
        //                               Pause -> title_pause_on_start(tid) = true
        //
        // The underlying config keys (title_enabled /
        // title_pause_on_start / default_on_start) are unchanged from the
        // previous pair-of-toggles UI, so existing configs are fully
        // backward compatible.
        //
        // Toggling Default Focus does a deferred swapTo<SettingsGui> so
        // the list is rebuilt immediately: the Custom Focus row appears
        // or disappears without any stale state.
        const bool init_default_focus = config::get_default_on_start(tid);
        auto default_focus = new tsl::elm::CompactToggleListItem(
            i18n::t(i18n::Str::DefaultFocus), init_default_focus, i18n::t(i18n::Str::On), i18n::t(i18n::Str::Off));
        default_focus->setStateChangedListener([tid](bool v) {
            config::set_default_on_start(tid, v);
            // Defer the rebuild to SettingsGui::update() so the full
            // onClick/handleInput call stack unwinds before swapTo fires.
            // Calling swapTo here directly would destroy the element while
            // its own onClick is still on the stack (use-after-free).
            s_settings_rebuild_pending = true;
            s_settings_rebuild_jump    = i18n::t(i18n::Str::DefaultFocus);
        });
        m_list->addItem(default_focus);

        // Only expose the per-title override when the user has opted out
        // of the global default — keeps the list clean by default.
        if (!init_default_focus) {
            // Pause takes priority over Play if both keys are somehow set
            // (matches resolvePerTitlePolicy's per-title order in
            // music_player.cpp).
            FocusMode initial = FocusMode::Pass;
            if (config::has_title_pause_on_start(tid) && config::get_title_pause_on_start(tid))
                initial = FocusMode::Pause;
            else if (config::has_title_enabled(tid) && config::get_title_enabled(tid))
                initial = FocusMode::Play;

            auto *custom_focus = new tsl::elm::CompactListItem(
                i18n::t(i18n::Str::CustomFocus), focusLabel(initial));
            // Render "Pass" faintly so it reads as "inactive", mirroring
            // how a ToggleListItem renders its OFF value.
            custom_focus->setValue(focusLabel(initial), initial == FocusMode::Pass);
            custom_focus->setClickListener(
                [custom_focus, state = initial, tid](u64 keys) mutable -> bool {
                    if (keys & HidNpadButton_A) {
                        state = focusNext(state);
                        switch (state) {
                            case FocusMode::Play:
                                config::set_title_enabled(tid, true);
                                config::clear_title_pause_on_start(tid);
                                break;
                            case FocusMode::Pause:
                                config::clear_title_enabled(tid);
                                config::set_title_pause_on_start(tid, true);
                                break;
                            case FocusMode::Pass:
                            default:
                                config::clear_title_enabled(tid);
                                config::clear_title_pause_on_start(tid);
                                break;
                        }
                        custom_focus->setValue(focusLabel(state),
                                               state == FocusMode::Pass);
                        return true;
                    }
                    return false;
                });
            m_list->addItem(custom_focus);
        }
    }

    // ---- Misc ----
    m_list->addItem(new tsl::elm::CompactCategoryHeader(
        sectionTitle("Playback", "Rules and language")));

    {
        auto modeLabel = []() -> const char* {
            switch (config::get_tune_mode()) {
                case config::TuneMode::Whitelist: return i18n::t(i18n::Str::ModeWhitelist);
                case config::TuneMode::Blacklist: return i18n::t(i18n::Str::ModeBlacklist);
                case config::TuneMode::Normal:
                default: return i18n::t(i18n::Str::ModeNormal);
            }
        };
        auto *mode_item = new tsl::elm::CompactListItem(
            i18n::t(i18n::Str::PlaybackMode), modeLabel());
        mode_item->setClickListener([mode_item, modeLabel](u64 keys) -> bool {
            if (!(keys & HidNpadButton_A))
                return false;
            config::TuneMode next = config::TuneMode::Normal;
            switch (config::get_tune_mode()) {
                case config::TuneMode::Normal: next = config::TuneMode::Whitelist; break;
                case config::TuneMode::Whitelist: next = config::TuneMode::Blacklist; break;
                case config::TuneMode::Blacklist: next = config::TuneMode::Normal; break;
            }
            config::set_tune_mode(next);
            mode_item->setValue(modeLabel());
            tuneApplyTitleFilter();
            return true;
        });
        m_list->addItem(mode_item);
    }

    if (tid && !at_home) {
        auto *whitelist_item = new tsl::elm::CompactToggleListItem(
            i18n::t(i18n::Str::WhitelistToggle), config::is_tid_whitelisted(tid), i18n::t(i18n::Str::On), i18n::t(i18n::Str::Off));
        whitelist_item->setStateChangedListener([tid](bool v) {
            config::set_tid_whitelisted(tid, v);
            if (v)
                config::set_tid_blacklisted(tid, false);
            tuneApplyTitleFilter();
            requestDeferredSettingsRebuild(i18n::t(i18n::Str::WhitelistToggle));
        });
        m_list->addItem(whitelist_item);

        auto *blacklist_item = new tsl::elm::CompactToggleListItem(
            i18n::t(i18n::Str::BlacklistToggle), config::is_tid_blacklisted(tid), i18n::t(i18n::Str::On), i18n::t(i18n::Str::Off));
        blacklist_item->setStateChangedListener([tid](bool v) {
            config::set_tid_blacklisted(tid, v);
            if (v)
                config::set_tid_whitelisted(tid, false);
            tuneApplyTitleFilter();
            requestDeferredSettingsRebuild(i18n::t(i18n::Str::BlacklistToggle));
        });
        m_list->addItem(blacklist_item);
    }

    {
        const size_t language_index = currentLanguageIndex();
        auto *language_item = new tsl::elm::CompactListItem(
            i18n::t(i18n::Str::Language), kLanguages[language_index].label);
        language_item->setClickListener(
            [](u64 keys) -> bool {
                if (keys & HidNpadButton_A) {
                    tsl::changeTo<LanguageGui>();
                    return true;
                }
                return false;
            });
        m_language_button = language_item;
        m_list->addItem(language_item);
    }

    // Title Focus — global default applied to any title whose per-title
    // "Default Focus" is ON (the factory default). Cycling tri-state:
    //
    //   Pass  — no policy action on title focus transitions
    //           (music simply keeps doing whatever it was doing).
    //   Play  — force music to play on every title focus transition.
    //   Pause — force music to pause on every title focus transition.
    //
    // Storage is unchanged (two mutually-exclusive bool keys,
    // play_on_title / pause_on_title). The cycling widget just replaces
    // the previous pair of ON/OFF toggles with a single list item.
    //
    // Sits at the top of Miscellaneous so the user can set the
    // system-wide behaviour before drilling into per-title overrides.
    {
        // Pause takes priority over Play if both keys are somehow set
        // (matches resolvePerTitlePolicy's global order in music_player.cpp).
        FocusMode initial = FocusMode::Pass;
        if (config::get_pause_on_title())
            initial = FocusMode::Pause;
        else if (config::get_play_on_title())
            initial = FocusMode::Play;

        auto *title_focus = new tsl::elm::CompactListItem(
            i18n::t(i18n::Str::TitleFocus), focusLabel(initial));
        title_focus->setValue(focusLabel(initial), initial == FocusMode::Pass);
        title_focus->setClickListener(
            [title_focus, state = initial](u64 keys) mutable -> bool {
                if (keys & HidNpadButton_A) {
                    state = focusNext(state);
                    switch (state) {
                        case FocusMode::Play:
                            config::set_play_on_title(true);
                            config::set_pause_on_title(false);
                            break;
                        case FocusMode::Pause:
                            config::set_play_on_title(false);
                            config::set_pause_on_title(true);
                            break;
                        case FocusMode::Pass:
                        default:
                            config::set_play_on_title(false);
                            config::set_pause_on_title(false);
                            break;
                    }
                    title_focus->setValue(focusLabel(state),
                                          state == FocusMode::Pass);
                    return true;
                }
                return false;
            });
        m_list->addItem(title_focus);
    }

    // Home Focus — cycling tri-state for the HOME menu press.
    // Always visible regardless of what title is running.
    //
    //   Pass  → no action when pressing HOME (music keeps its current state).
    //   Play  → music plays  when pressing HOME.
    //   Pause → music pauses when pressing HOME.
    //
    // Storage uses the same two mutually-exclusive keys as Custom Focus:
    //   Play  → title_enabled(kHomeScreenTid)        = true
    //   Pause → title_pause_on_start(kHomeScreenTid) = true
    //   Pass  → both keys absent
    {
        FocusMode home_initial = FocusMode::Pass;
        if (config::has_title_pause_on_start(kHomeScreenTid) && config::get_title_pause_on_start(kHomeScreenTid))
            home_initial = FocusMode::Pause;
        else if (config::has_title_enabled(kHomeScreenTid) && config::get_title_enabled(kHomeScreenTid))
            home_initial = FocusMode::Play;

        auto *home_focus = new tsl::elm::CompactListItem(
            i18n::t(i18n::Str::HomeFocus), focusLabel(home_initial));
        home_focus->setValue(focusLabel(home_initial), home_initial == FocusMode::Pass);
        home_focus->setClickListener(
            [home_focus, state = home_initial](u64 keys) mutable -> bool {
                if (keys & HidNpadButton_A) {
                    state = focusNext(state);
                    switch (state) {
                        case FocusMode::Play:
                            config::set_title_enabled(kHomeScreenTid, true);
                            config::clear_title_pause_on_start(kHomeScreenTid);
                            break;
                        case FocusMode::Pause:
                            config::clear_title_enabled(kHomeScreenTid);
                            config::set_title_pause_on_start(kHomeScreenTid, true);
                            break;
                        case FocusMode::Pass:
                        default:
                            config::clear_title_enabled(kHomeScreenTid);
                            config::clear_title_pause_on_start(kHomeScreenTid);
                            break;
                    }
                    home_focus->setValue(focusLabel(state), state == FocusMode::Pass);
                    return true;
                }
                return false;
            });
        m_list->addItem(home_focus);
    }

    // Keep all boot and system-UI playback policies behind one deliberate
    // entry point. The child GUI applies each toggle to the running sysmodule
    // through IPC instead of only changing this overlay process's cache.
    auto *startup_settings = new tsl::elm::CompactListItem(
        i18n::t(i18n::Str::StartupSettings), ult::DROPDOWN_SYMBOL);
    startup_settings->setClickListener([](u64 keys) -> bool {
        if (keys & HidNpadButton_A) {
            tsl::changeTo<StartupSettingsGui>();
            return true;
        }
        return false;
    });
    m_list->addItem(startup_settings);

    auto *album_art = new tsl::elm::CompactToggleListItem(
        i18n::t(i18n::Str::ShowAlbumArt), config::get_show_album_art(),
        i18n::t(i18n::Str::On), i18n::t(i18n::Str::Off));
    album_art->setStateChangedListener(config::set_show_album_art);
    m_list->addItem(album_art);

    auto exit_button = new tsl::elm::CompactSilentListItem(i18n::t(i18n::Str::StopRyazhTune));
    exit_button->setValue("\uE071", true);
    exit_button->setClickListener([exit_button](u64 keys) -> bool {
        if (keys & HidNpadButton_A) {
            //tsl::shiftItemFocus(exit_button);
            tuneQuit();
            tsl::goBack();
            return true;
        }
        return false;
    });
    m_list->addItem(exit_button);

    m_frame->setContent(m_list);

    // Auto-jump to whichever music source is actively playing so the user
    // lands directly on the relevant button rather than the first item.
    if (!m_jump_to.empty()) {
        m_list->jumpToItem(m_jump_to);
    } else if (init_inPlaylist && init_hasTrack) {
        m_list->jumpToItem(play_ctx::activePlaylistLabel());
    } else if (init_inFolder && init_hasTrack) {
        m_list->jumpToItem(i18n::t(i18n::Str::Browse));
    }

    return m_frame;
}

// ---------------------------------------------------------------------------
void SettingsGui::update() {
    i18n::syncFromConfig();

    if (s_settings_locale_rebuild) {
        s_settings_locale_rebuild = false;
        tsl::swapTo<SettingsGui>();
        return;
    }

    // Consume any pending rebuild request.  This is set by the "Default On
    // Start" listener and intentionally deferred here so the swapTo fires
    // after the full onClick/handleInput chain has returned — not while the
    // toggle element is still mid-callback.
    if (s_settings_rebuild_pending) {
        s_settings_rebuild_pending = false;
        tsl::swapTo<SettingsGui>(std::move(s_settings_rebuild_jump));
        return;
    }

    /* Poll IPC on a throttled schedule — it's a syscall.
       Button label updates run every tick so values snap back instantly
       the moment SettingsGui resumes after a child GUI is popped. */
    //static u8 tick = 0;
    //if ((++tick % 15) == 0)
    play_ctx::poll();

    // Re-check the running title every tick (cheap — just reads globals set by
    // pm::getCurrentPidTid which was already called recently by play_ctx::poll).
    {
        u64 pid{}, tid{};
        pm::getCurrentPidTid(&pid, &tid);
        if (tid != m_last_tid) {
            m_tid      = tid;
            m_last_tid = tid;

            // Format the new title ID.
            char buf[19];
            std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(tid));
            const std::string label(buf);

            // Refresh the "Game (default)" slider — relabel and reload preset.
            if (m_game_default_slider) {
                m_game_default_slider->setLabel(label);
                float vol = 1.f;
                tuneGetDefaultTitleVolume(&vol);
                if (tid) vol = config::get_title_volume(tid);
                const u8 pct = static_cast<u8>(std::clamp(vol * 100.f + 0.5f, 0.f, 100.f));
                m_game_default_slider->setProgress(pct);
                m_game_default_vol = pct;
            }
        }
    }

    const bool inPlaylist = (play_ctx::source() == play_ctx::Source::Playlist);
    const bool inFolder   = (play_ctx::source() == play_ctx::Source::Folder);
    const bool hasTrack   = (play_ctx::currentPath()[0] != '\0');

    if (m_queue_button) {
        if (inPlaylist && hasTrack) {
            m_queue_button->setValue(ult::INPROGRESS_SYMBOL);
        } else {
            const u32 count = play_ctx::savedPlaylistSize();
            m_last_count = count;
            m_queue_button->setValue(i18n::trackCountLabel(count));
        }
    }

    if (m_browser_button) {
        m_browser_button->setValue(
            (inFolder && hasTrack) ? ult::INPROGRESS_SYMBOL : ult::DROPDOWN_SYMBOL);
    }

    if (m_language_button) {
        m_language_button->setValue(kLanguages[currentLanguageIndex()].label);
    }

    if (m_equalizer_button && s_equalizer_state_changed) {
        s_equalizer_state_changed = false;
        TuneEqualizerSettings settings{};
        if (R_SUCCEEDED(tuneGetEqualizerSettings(&settings))) {
            m_equalizer_button->setValue(
                settings.enabled ? equalizerTargetLabel(settings.target)
                                 : i18n::t(i18n::Str::Off),
                settings.enabled == 0);
        }
    }
}

// ---------------------------------------------------------------------------
bool SettingsGui::handleInput(u64 keysDown, u64 keysHeld, const HidTouchState &touchPos,
                              HidAnalogStickState joyStickPosLeft,
                              HidAnalogStickState joyStickPosRight) {

    if (ult::simulatedNextPage.exchange(false, std::memory_order_acq_rel)) {
        setPlayerRightDest(PlayerRightDest::Settings);
        tsl::swapTo<MainGui>();
        triggerNavigationFeedback();
        return true;
    }

    // Settings replaces the player at the same stack depth, so Tesla's
    // default B action would close the overlay. Make B consistently return to
    // the player instead. Horizontal input remains available to sliders.
    if (keysDown & HidNpadButton_B) {
        setPlayerRightDest(PlayerRightDest::Settings);
        tsl::swapTo<MainGui>();
        triggerExitFeedback();
        return true;
    }

    // Y — mute/restore toggle on the focused volume slider.
    // If the slider is at any non-zero value, back it up and set to 0.
    // If it is already at 0, restore from the backup (or 100 if no backup).
    // The backup values are written to disk so they survive overlay reopen.
    if (keysDown & KEY_Y) {
        auto doMuteToggle = [&](VolumeTrackBar* slider, u8& vol, u8& backup,
                                std::function<void(u8)> applyFn) -> bool {
            if (!slider || !slider->hasFocus()) return false;
            if (vol > 0) {
                backup = vol;           // store current level
                vol    = 0;
            } else {
                vol = (backup > 0) ? backup : static_cast<u8>(100);  // restore
            }
            slider->setProgress(vol);
            applyFn(vol);
            writeVolBackups(m_music_vol_backup, m_game_vol_backup, m_game_default_vol_backup);
            triggerNavigationFeedback();
            return true;
        };

        if (doMuteToggle(m_music_slider, m_music_vol, m_music_vol_backup,
            [](u8 v) { tuneSetVolume(float(v) / 100.f); }))
            return true;

        if (doMuteToggle(m_game_slider, m_game_vol, m_game_vol_backup,
            [this](u8 v) {
                const float fv = float(v) / 100.f;
                tuneSetTitleVolume(fv);
                config::set_title_volume(m_tid, fv);
            }))
            return true;

        if (doMuteToggle(m_game_default_slider, m_game_default_vol, m_game_default_vol_backup,
            [](u8 v) { tuneSetDefaultTitleVolume(float(v) / 100.f); }))
            return true;
    }

    if (SysTuneGui::handleInput(keysDown, keysHeld, touchPos, joyStickPosLeft, joyStickPosRight))
        return true;

    return false;
}
