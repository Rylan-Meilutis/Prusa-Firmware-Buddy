#include "leds/side_strip_handler.hpp"
#include <leds/led_manager.hpp>
#include <leds/status_leds_handler.hpp>
#include <led_animation_controller/simple_transition_controller.hpp>
#include "marlin_server.hpp"
#include <marlin_vars.hpp>
#include <warning_type.hpp>
#include <option/has_chamber_filtration_api.h>
#include <option/has_i2c_expander.h>
#include <option/xbuddy_extension_variant.h>
#include <leds/external_light_bar.hpp>
#include <timing.h>
#include <algorithm>

#if HAS_CHAMBER_FILTRATION_API()
    #include <feature/chamber_filtration/chamber_filtration.hpp>
#endif
#include <config_store/store_instance.hpp>
#include <feature/light_dimming/light_dimmer.hpp>

namespace leds {

static constexpr uint32_t screen_brightness_wake_ms = 30000;
static constexpr uint32_t startup_activity_duration_ms = 30000;

static uint8_t active_screen_brightness() {
    return clamp_screen_brightness(
        LightState::active,
        (config_store().screen_brightness_by_state.get() >> light_state_shift(LightState::active)) & 0xff);
}

static SimpleTransitionController &controller_instance() {
    static SimpleTransitionController instance;
    return instance;
}

static bool print_active_for_leds() {
    const auto state = marlin_vars().print_state.get();
    return state == marlin_server::State::PrintInit
        || state == marlin_server::State::SerialPrintInit
        || marlin_server::is_printing_state(state)
        || marlin_server::is_extended_paused_state(state)
        || marlin_server::serial_print_active();
}

static bool guided_activity_active() {
    const auto print_state = marlin_vars().print_state.get();
    const bool result_screen = print_state == marlin_server::State::Finished
        || print_state == marlin_server::State::Aborted
        || print_state == marlin_server::State::Idle
        || print_state == marlin_server::State::Exit;
    return marlin_vars().peek_fsm_states([result_screen](const fsm::States &states) {
        for (size_t index = 0; index < static_cast<size_t>(ClientFSM::_count); ++index) {
            const auto type = static_cast<ClientFSM>(index);
            const auto &data = states[type];
            if (!data) {
                continue;
            }
            // A retained local/serial result page is not an ongoing operation.
            // Real warnings and other workflows underneath it still own holds.
            if (result_screen && (type == ClientFSM::Printing || type == ClientFSM::Serial_printing)) {
                continue;
            }
            if (type == ClientFSM::Warning) {
                const auto warning = static_cast<WarningType>(data->GetData()[0]);
                // A timeout reports completed heater shutdown, not ongoing
                // activity. Keep the warning visible but allow normal dim/off.
                if (warning == WarningType::NozzleTimeout || warning == WarningType::HeatersTimeout) {
                    continue;
                }
            }
            // A workflow underneath a timeout warning still owns its hold.
            return true;
        }
        return false;
    });
}

static LightState light_state_for_strip_state(SideStripState state) {
    switch (state) {
    case SideStripState::printing:
        return LightState::printing;
    case SideStripState::active:
    case SideStripState::custom_color:
        return LightState::active;
    case SideStripState::dimmed:
    case SideStripState::idle:
        return LightState::idle;
    case SideStripState::off:
    case SideStripState::unknown:
        return LightState::deep_idle;
    }
    return LightState::deep_idle;
}

static LightState screen_light_state_for_strip_state(SideStripState state, bool print_active, LightState resolved) {
    // A UI/settings refresh invalidates the requested state, not the rendered
    // brightness. Keep the LCD stable until the lighting task resolves it.
    return state == SideStripState::unknown ? (print_active ? LightState::printing : resolved) : light_state_for_strip_state(state);
}

static uint8_t packed_screen_brightness(uint32_t values, LightState state) {
    return clamp_screen_brightness(state, (values >> light_state_shift(state)) & 0xff);
}

static uint8_t effective_screen_brightness(LightState state) {
    const bool dim = LEDManager::instance().get_lcd_dimming_enabled();
    if (!dim && (state == LightState::idle || state == LightState::deep_idle)) {
        state = LightState::active;
    }
    const auto brightness = packed_screen_brightness(config_store().screen_brightness_by_state.get(), state);
    auto &dimmer = buddy::LightDimmer::instance();
    if (dim && state == LightState::printing && dimmer.get_mode() == buddy::DimmingMode::always) {
        return (dimmer.brightness(brightness * 255 / 100, buddy::DimDuringAlerts::no) * 100 + 127) / 255;
    }
    return brightness;
}

SideStripHandler &SideStripHandler::instance() {
    static SideStripHandler instance;
    return instance;
}

SideStripHandler::SideStripHandler() {
    load_config();
}

void SideStripHandler::startup_activity_ping() {
    std::lock_guard lock(mutex);
    startup_activity_started_ms = ticks_ms();
    startup_activity_active = true;
    host_idle_override = false;
}

void SideStripHandler::activity_ping() {
    // Do not hold the side-strip mutex while taking the status handler's mutex.
    StatusLedsHandler::instance().activity_ping();
    std::lock_guard lock(mutex);
    screen_forced_off = false;
    if (chamber_mode_state.resume_on_activity()) {
        state = SideStripState::unknown;
    }
    rme_hold.release_automatically();
    startup_activity_active = false;
    host_idle_override = false;
    active_timestamp_ms = ticks_ms();
}

void SideStripHandler::event_ping() {
    std::lock_guard lock(mutex);
    if (chamber_mode_state.resume_on_activity()) {
        state = SideStripState::unknown;
    }
    rme_hold.release_automatically();
    startup_activity_active = false;
    host_idle_override = false;
    active_timestamp_ms = ticks_ms();
}

void SideStripHandler::idle_ping() {
    std::lock_guard lock(mutex);
    rme_hold.release_automatically();
    startup_activity_active = false;
    host_idle_override = true;
    if (!door_open_for_leds) {
        post_print_hold = false;
        post_print_hold_dismissed = true;
        post_print_hold_seen_door_open = false;
        active_timestamp_ms = 0;
        state = SideStripState::unknown;
    }
}

void SideStripHandler::print_finished_ping() {
    std::lock_guard lock(mutex);
    host_idle_override = false;
    print_or_filter_active_prev = false;
    post_print_hold_seen_door_open = door_open_for_leds;
    post_print_hold_dismissed = false;
    if (post_print_hold_enabled) {
        post_print_hold = true;
        active_timestamp_ms = ticks_ms();
        state = SideStripState::unknown;
    } else {
        post_print_hold = false;
        active_timestamp_ms = 0;
    }
}

void SideStripHandler::begin_operation_hold() {
    std::lock_guard lock(mutex);
    if (operation_hold_count != UINT8_MAX) {
        ++operation_hold_count;
    }
    host_idle_override = false;
    state = SideStripState::unknown;
}

void SideStripHandler::end_operation_hold() {
    std::lock_guard lock(mutex);
    if (operation_hold_count > 0) {
        --operation_hold_count;
    }
    active_timestamp_ms = ticks_ms();
    state = SideStripState::unknown;
}

void SideStripHandler::set_door_open(bool open, uint16_t raw_data) {
    std::lock_guard lock(mutex);

    if (door_open_for_leds == open) {
        door_raw_data = raw_data;
        return;
    }

    const bool was_open = door_open_for_leds;
    rme_hold.release_automatically();
    door_open_for_leds = open;
    door_raw_data = raw_data;

    if (post_print_hold && marlin_vars().print_state == marlin_server::State::Finished) {
        if (open) {
            post_print_hold_seen_door_open = true;
        } else if (was_open && post_print_hold_seen_door_open) {
            post_print_hold = false;
            post_print_hold_dismissed = true;
            post_print_hold_seen_door_open = false;
            active_timestamp_ms = 0;
            state = SideStripState::unknown;
        }
    }

    if (open || was_open) {
        screen_forced_off = false;
        if (chamber_mode_state.resume_on_activity()) {
            state = SideStripState::unknown;
        }
        host_idle_override = false;
        active_timestamp_ms = ticks_ms();
        const LightState light_state = screen_light_state_for_strip_state(state, print_active_for_leds(), resolved_light_state);
        const uint8_t brightness = light_state == LightState::printing && print_screen_brightness_overridden
            ? print_screen_brightness_override
            : effective_screen_brightness(light_state);
        if ((light_state == LightState::idle || light_state == LightState::deep_idle || light_state == LightState::printing) && brightness < 15) {
            screen_brightness_wake_from_print_override = light_state == LightState::printing;
            screen_brightness_wake_percent = screen_brightness_wake_from_print_override ? minimum_screen_brightness(LightState::active) : active_screen_brightness();
            screen_brightness_wake_until_ms = active_timestamp_ms + screen_brightness_wake_ms;
            state = SideStripState::unknown;
        }
    }
}

void SideStripHandler::set_custom_color(ColorRGBW color, uint32_t duration_ms, uint32_t transition_ms) {
    std::lock_guard lock(mutex);
    custom_color.emplace(color, ticks_ms(), duration_ms, transition_ms);
    state = SideStripState::unknown;
}

void SideStripHandler::update() {
    std::lock_guard lock(mutex);
    const uint32_t time_ms = ticks_ms();
    if (chamber_mode_state.apply_door_hold(door_open_for_leds && door_holds_active)) {
        state = SideStripState::unknown;
    }
    if (chamber_mode_state.expire(time_ms, activity_timeout_s)) {
        restart_idle_countdown(time_ms);
        state = SideStripState::unknown;
    }
    const auto printer_state = marlin_vars().print_state.get();
    const bool print_active = print_active_for_leds() && !host_idle_override;
    if (print_active) {
        rme_hold.release_automatically();
    }

    auto &controller = controller_instance();
    if (!print_active && !rme_hold.active() && custom_color && (custom_color->duration_ms == 0 || time_ms - custom_color->start_ms < custom_color->duration_ms)) {
        change_state(SideStripState::custom_color);
    } else {
        custom_color.reset();

        if (startup_activity_active
            && !startup_activity_within_window(startup_activity_started_ms, time_ms, startup_activity_duration_ms)) {
            startup_activity_active = false;
        }
        // A finished-print screen may remain open while post-print filtration runs.
        // It must not keep the chamber lights and LCD awake indefinitely.
        const bool guided_activity = guided_activity_active() && !host_idle_override;
        const bool terminal_print_state = printer_state == marlin_server::State::Finished || printer_state == marlin_server::State::Aborted || printer_state == marlin_server::State::Idle || printer_state == marlin_server::State::Exit;
        // Long-running local operations do not all own an FSM dialog. Keep an
        // open setup/control screen readable while the head or bed is moving,
        // then start the normal activity timeout when the operation ends.
        // An explicit host idle override remains authoritative.
        const bool machine_activity = machine_operation_holds_active(print_active, terminal_print_state, host_idle_override, operation_hold_count > 0);

        if (print_active && !print_override_session_active) {
            // Idle Locked/Timed selections must not survive a print and
            // override the normal post-print activity countdown.
            chamber_mode_state.mode = -1;
            print_brightness_overridden = false;
            print_screen_brightness_overridden = false;
            screen_brightness_wake_until_ms = 0;
            screen_brightness_wake_from_print_override = false;
            print_override_session_active = true;
        } else if (!print_active && terminal_print_state && print_override_session_active) {
            screen_forced_off = false;
            restart_idle_countdown(time_ms);
            print_chamber_mode.reset();
            print_brightness_overridden = false;
            print_screen_brightness_overridden = false;
            screen_brightness_wake_until_ms = 0;
            screen_brightness_wake_from_print_override = false;
            print_override_session_active = false;
        }

        if (print_active) {
            print_or_filter_active_prev = true;
            post_print_hold = false;
            post_print_hold_dismissed = false;
            post_print_hold_seen_door_open = false;
            change_state(SideStripState::printing);

        } else {
            if (print_or_filter_active_prev && printer_state == marlin_server::State::Finishing_WaitIdle) {
                active_timestamp_ms = time_ms;
            } else if (print_or_filter_active_prev && printer_state == marlin_server::State::Finished && post_print_hold_enabled) {
                print_or_filter_active_prev = false;
                post_print_hold = true;
                post_print_hold_dismissed = false;
                post_print_hold_seen_door_open = door_open_for_leds;
                active_timestamp_ms = time_ms;
            } else if (print_or_filter_active_prev && printer_state == marlin_server::State::Finished) {
                print_or_filter_active_prev = false;
                active_timestamp_ms = 0;
            } else if (print_or_filter_active_prev && marlin_server::finishing_or_finished()) {
                active_timestamp_ms = time_ms;
            } else if (print_or_filter_active_prev && !marlin_server::finishing_or_finished()) {
                print_or_filter_active_prev = false;
                active_timestamp_ms = time_ms;
            }

            if (rme_hold.active()) {
                change_state(SideStripState::active);
            } else if (startup_activity_active) {
                change_state(SideStripState::active);
            } else if (guided_activity || machine_activity) {
                active_timestamp_ms = time_ms;
                change_state(SideStripState::active);
            } else if (door_open_for_leds && door_holds_active) {
                change_state(SideStripState::active);
            } else if (active_timestamp_ms == 0) {
                change_state(SideStripState::off);
                controller.update();
                return;
            } else {
                const uint32_t elapsed_ms = time_ms - active_timestamp_ms;
                const uint32_t off_timeout_ms = static_cast<uint32_t>(off_timeout_s) * 1000;
                const uint32_t dim_timeout_ms = static_cast<uint32_t>(activity_timeout_s) * 1000;

                if (off_timeout_ms > 0 && elapsed_ms >= dim_timeout_ms && elapsed_ms - dim_timeout_ms >= off_timeout_ms) {
                    active_timestamp_ms = 0;
                    change_state(SideStripState::off);
                } else if (elapsed_ms >= dim_timeout_ms && get_dimming_enabled() != buddy::DimmingMode::never) {
                    change_state(SideStripState::dimmed);
                } else {
                    change_state(SideStripState::active);
                }
            }
        }
    }
    controller.update();
}

rme_light_hold::SetResult SideStripHandler::set_rme_active_hold(const bool active) {
    std::lock_guard lock(mutex);
    const auto result = rme_hold.set_from_host(active, print_active_for_leds());
    if (result == rme_light_hold::SetResult::changed) {
        state = SideStripState::unknown;
    }
    return result;
}

void SideStripHandler::set_chamber_mode(const uint8_t mode) {
    if (mode > 2) {
        return;
    }
    std::lock_guard lock(mutex);
    const uint32_t now = ticks_ms();
    if (print_active_for_leds()) {
        print_chamber_mode.set(mode);
        state = SideStripState::unknown;
        return;
    }
    chamber_mode_state.set(mode, now);
    chamber_mode_state.apply_door_hold(door_open_for_leds && door_holds_active);
    restart_idle_countdown(now);
    state = SideStripState::unknown;
}

void SideStripHandler::set_screen_on(const bool on) {
    std::lock_guard lock(mutex);
    screen_forced_off = !on;
    if (print_active_for_leds()) {
        // On resumes the configured print profile; Off is temporary darkness.
        // Neither selection may pin the post-print screen awake.
        print_screen_brightness_override = 0;
        print_screen_brightness_overridden = !on;
        screen_brightness_wake_until_ms = 0;
        screen_brightness_wake_from_print_override = false;
        return;
    }
    if (on) {
        restart_idle_countdown(ticks_ms());
    }
    screen_brightness_wake_until_ms = on ? ticks_ms() + screen_brightness_wake_ms : 0;
    screen_brightness_wake_percent = active_screen_brightness();
    screen_brightness_wake_from_print_override = false;
}

void SideStripHandler::restart_idle_countdown(const uint32_t now) {
    // Caller holds mutex. The chamber selector supersedes legacy host holds
    // and custom colors, but must not override printing, operations or doors.
    rme_light_mode::restart_idle_countdown(rme_hold, active_timestamp_ms, now, door_open_for_leds && door_holds_active);
    custom_color.reset();
    startup_activity_active = false;
    host_idle_override = false;
}

uint8_t SideStripHandler::chamber_mode() const {
    const auto brightness = current_chamber_brightness();
    std::lock_guard lock(mutex);
    return rme_light_mode::reported_mode(print_active_for_leds(), chamber_mode_state.mode == 2 || rme_hold.active(), brightness);
}

int8_t SideStripHandler::chamber_mode_override() const {
    std::lock_guard lock(mutex);
    if (print_active_for_leds()) {
        return print_chamber_mode.mode;
    }
    return chamber_mode_state.mode;
}

bool SideStripHandler::chamber_print_active() const {
    return print_active_for_leds();
}

void SideStripHandler::release_rme_active_hold_automatically() {
    std::lock_guard lock(mutex);
    if (rme_hold.active()) {
        rme_hold.release_automatically();
        state = SideStripState::unknown;
    }
}

void SideStripHandler::release_rme_active_hold_with_session() {
    std::lock_guard lock(mutex);
    chamber_mode_state.mode = -1;
    state = SideStripState::unknown;
    if (rme_hold.active()) {
        rme_hold.release_with_session();
        state = SideStripState::unknown;
    } else {
        rme_hold.release_with_session();
    }
}

bool SideStripHandler::rme_active_hold() const {
    std::lock_guard lock(mutex);
    return rme_hold.active();
}

bool SideStripHandler::consume_rme_hold_automatic_release() {
    std::lock_guard lock(mutex);
    return rme_hold.consume_automatic_release();
}

void SideStripHandler::load_config() {
    std::lock_guard lock(mutex);
    print_brightness = config_store().side_leds_print_brightness.get();
    max_brightness = config_store().side_leds_max_brightness.get();
    deep_idle_brightness = config_store().side_leds_deep_idle_brightness.get();
    main_light_state_mask = config_store().side_leds_state_mask.get();
    activity_timeout_s = config_store().side_leds_activity_timeout_s.get();
    event_timeout_s = config_store().side_leds_event_timeout_s.get();
    off_timeout_s = config_store().side_leds_off_timeout_s.get();
    door_holds_active = config_store().side_leds_door_holds_active.get();
    post_print_hold_enabled = config_store().post_print_led_hold_enabled.get();
    // Set state to off to force a change of state that will transition to the new brightness
    state = SideStripState::unknown;
}

uint8_t SideStripHandler::get_max_brightness() const {
    std::lock_guard lock(mutex);
    return max_brightness;
}

void SideStripHandler::set_max_brightness(uint8_t value) {
    config_store().side_leds_max_brightness.set(value);
    std::lock_guard lock(mutex);
    max_brightness = value;
    // Force a state refresh so the current state's color is recalculated.
    state = SideStripState::unknown;
}

uint8_t SideStripHandler::get_dimmed_brightness() const {
    return buddy::LightDimmer::instance().get_dimmed_brightness();
}

void SideStripHandler::set_dimmed_brightness(uint8_t value) {
    set_brightness(LightState::idle, value);
}

buddy::DimmingMode SideStripHandler::get_dimming_enabled() const {
    return buddy::LightDimmer::instance().get_mode();
}

void SideStripHandler::set_dimming_enabled(buddy::DimmingMode value) {
    buddy::LightDimmer::instance().set_mode(value);
    std::lock_guard lock(mutex);
    state = SideStripState::unknown;
}

bool SideStripHandler::get_main_light_enabled(LightState state) const {
    std::lock_guard lock(mutex);
    return main_light_state_mask & light_state_bit(state);
}

void SideStripHandler::set_main_light_enabled(LightState state, bool value) {
    std::lock_guard lock(mutex);
    const uint8_t bit = light_state_bit(state);
    if (value) {
        main_light_state_mask |= bit;
    } else {
        main_light_state_mask &= ~bit;
    }
    config_store().side_leds_state_mask.set(main_light_state_mask);
    if (state == LightState::printing) {
        print_brightness_overridden = false;
    }
    this->state = SideStripState::unknown;
}

uint8_t SideStripHandler::get_brightness(LightState state) const {
    std::lock_guard lock(mutex);
    switch (state) {
    case LightState::deep_idle:
        return deep_idle_brightness;
    case LightState::idle:
        return get_dimmed_brightness();
    case LightState::active:
        return max_brightness;
    case LightState::printing:
        return print_brightness;
    }
    return 0;
}

void SideStripHandler::set_brightness(LightState state, uint8_t value) {
    std::lock_guard lock(mutex);

    switch (state) {
    case LightState::deep_idle:
        config_store().side_leds_deep_idle_brightness.set(value);
        deep_idle_brightness = value;
        break;
    case LightState::idle:
        buddy::LightDimmer::instance().set_dimmed_brightness(value);
        break;
    case LightState::active:
        config_store().side_leds_max_brightness.set(value);
        max_brightness = value;
        break;
    case LightState::printing:
        config_store().side_leds_print_brightness.set(value);
        print_brightness = value;
        print_brightness_overridden = false;
        break;
    }
    this->state = SideStripState::unknown;
}

uint8_t SideStripHandler::get_screen_brightness(LightState state) const {
    return packed_screen_brightness(config_store().screen_brightness_by_state.get(), state);
}

void SideStripHandler::set_screen_brightness(LightState state, uint8_t value) {
    value = clamp_screen_brightness(state, value);

    const uint8_t shift = light_state_shift(state);
    const uint32_t stored = config_store().screen_brightness_by_state.get();
    config_store().screen_brightness_by_state.set((stored & ~(0xffu << shift)) | (static_cast<uint32_t>(value) << shift));
}

uint8_t SideStripHandler::current_screen_brightness() const {
    std::lock_guard lock(mutex);
    if (screen_forced_off) {
        return 0;
    }
    if (screen_brightness_wake_from_print_override && screen_brightness_wake_until_ms
        && ticks_diff(ticks_ms(), screen_brightness_wake_until_ms) < 0
        && print_active_for_leds() && print_screen_brightness_overridden && print_screen_brightness_override < 15) {
        return screen_brightness_wake_percent;
    }
    if (screen_brightness_wake_until_ms && ticks_diff(ticks_ms(), screen_brightness_wake_until_ms) < 0) {
        return screen_brightness_wake_percent;
    }
    const LightState light_state = screen_light_state_for_strip_state(state, print_active_for_leds(), resolved_light_state);
    if (light_state == LightState::printing && print_active_for_leds() && print_screen_brightness_overridden) {
        return print_screen_brightness_override;
    }
    return effective_screen_brightness(light_state);
}

bool SideStripHandler::wake_screen_from_dim_idle() {
    std::lock_guard lock(mutex);
    if (screen_forced_off) {
        screen_forced_off = false;
        screen_brightness_wake_percent = active_screen_brightness();
        screen_brightness_wake_until_ms = ticks_ms() + screen_brightness_wake_ms;
        screen_brightness_wake_from_print_override = false;
        return true;
    }
    if ((screen_brightness_wake_from_print_override && screen_brightness_wake_until_ms
            && ticks_diff(ticks_ms(), screen_brightness_wake_until_ms) < 0
            && print_active_for_leds() && print_screen_brightness_overridden && print_screen_brightness_override < 15)
        || (screen_brightness_wake_until_ms && ticks_diff(ticks_ms(), screen_brightness_wake_until_ms) < 0)) {
        return false;
    }
    const LightState light_state = screen_light_state_for_strip_state(state, print_active_for_leds(), resolved_light_state);
    const uint8_t brightness = light_state == LightState::printing && print_screen_brightness_overridden
        ? print_screen_brightness_override
        : effective_screen_brightness(light_state);
    const bool wake_from_dim = (light_state == LightState::idle || light_state == LightState::deep_idle || light_state == LightState::printing)
        && brightness < 15;
    if (wake_from_dim) {
        host_idle_override = false;
        active_timestamp_ms = ticks_ms();
        screen_brightness_wake_from_print_override = light_state == LightState::printing;
        screen_brightness_wake_percent = screen_brightness_wake_from_print_override ? minimum_screen_brightness(LightState::active) : active_screen_brightness();
        screen_brightness_wake_until_ms = active_timestamp_ms + screen_brightness_wake_ms;
        state = SideStripState::unknown;
    }
    return wake_from_dim;
}

bool SideStripHandler::get_door_holds_active() const {
    std::lock_guard lock(mutex);
    return door_holds_active;
}

void SideStripHandler::set_door_holds_active(bool value) {
    config_store().side_leds_door_holds_active.set(value);
    std::lock_guard lock(mutex);
    door_holds_active = value;
    if (!door_holds_active && door_open_for_leds) {
        active_timestamp_ms = ticks_ms();
    }
}

uint16_t SideStripHandler::get_activity_timeout_s() const {
    std::lock_guard lock(mutex);
    return activity_timeout_s;
}

void SideStripHandler::set_activity_timeout_s(uint16_t value) {
    config_store().side_leds_activity_timeout_s.set(value);
    std::lock_guard lock(mutex);
    activity_timeout_s = value;
}

uint16_t SideStripHandler::get_event_timeout_s() const {
    std::lock_guard lock(mutex);
    return event_timeout_s;
}

void SideStripHandler::set_event_timeout_s(uint16_t value) {
    config_store().side_leds_event_timeout_s.set(value);
    std::lock_guard lock(mutex);
    event_timeout_s = value;
}

uint16_t SideStripHandler::get_off_timeout_s() const {
    std::lock_guard lock(mutex);
    return off_timeout_s;
}

void SideStripHandler::set_off_timeout_s(uint16_t value) {
    config_store().side_leds_off_timeout_s.set(value);
    std::lock_guard lock(mutex);
    off_timeout_s = value;
}

bool SideStripHandler::get_post_print_hold_enabled() const {
    std::lock_guard lock(mutex);
    return post_print_hold_enabled;
}

void SideStripHandler::set_post_print_hold_enabled(bool value) {
    config_store().post_print_led_hold_enabled.set(value);
    std::lock_guard lock(mutex);
    post_print_hold_enabled = value;
    if (!post_print_hold_enabled) {
        post_print_hold = false;
        post_print_hold_dismissed = false;
        post_print_hold_seen_door_open = false;
    }
}

bool SideStripHandler::post_print_hold_active() const {
    std::lock_guard lock(mutex);
    return post_print_hold && state != SideStripState::off;
}

bool SideStripHandler::post_print_status_dismissed() const {
    std::lock_guard lock(mutex);
    return post_print_hold_dismissed;
}

uint8_t SideStripHandler::get_print_brightness() const {
    std::lock_guard lock(mutex);
    return print_brightness;
}

void SideStripHandler::set_print_brightness(uint8_t value) {
    config_store().side_leds_print_brightness.set(value);
    std::lock_guard lock(mutex);
    print_brightness = value;
    state = print_active_for_leds() ? SideStripState::printing : SideStripState::unknown;
}

uint8_t SideStripHandler::get_print_light_brightness() const {
    std::lock_guard lock(mutex);
    if (print_active_for_leds()) {
        return print_chamber_mode.brightness(main_light_state_mask & light_state_bit(LightState::printing), print_brightness_overridden ? print_brightness_override : print_brightness, main_light_state_mask & light_state_bit(LightState::active), max_brightness);
    }
    if (chamber_mode_state.mode >= 0) {
        return rme_light_mode::active_profile_brightness(chamber_mode_state.mode, main_light_state_mask & light_state_bit(LightState::active), max_brightness);
    }
    return print_active_for_leds() && print_brightness_overridden ? print_brightness_override : print_brightness;
}

void SideStripHandler::set_print_light_brightness(uint8_t value) {
    std::lock_guard lock(mutex);
    print_chamber_mode.reset();
    chamber_mode_state.mode = -1;
    print_brightness_override = value;
    print_brightness_overridden = true;
    host_idle_override = false;
    state = SideStripState::unknown;
}

bool SideStripHandler::print_light_override_active() const {
    std::lock_guard lock(mutex);
    return print_active_for_leds() && print_brightness_overridden;
}

uint8_t SideStripHandler::print_light_override_brightness() const {
    std::lock_guard lock(mutex);
    return print_active_for_leds() && print_brightness_overridden ? print_brightness_override : print_brightness;
}

uint8_t SideStripHandler::get_print_screen_brightness() const {
    std::lock_guard lock(mutex);
    if (print_active_for_leds() && print_screen_brightness_overridden) {
        return print_screen_brightness_override;
    }
    return packed_screen_brightness(config_store().screen_brightness_by_state.get(), LightState::printing);
}

void SideStripHandler::set_print_screen_brightness(uint8_t value) {
    std::lock_guard lock(mutex);
    screen_forced_off = false;
    print_screen_brightness_override = std::min<uint8_t>(value, 100);
    print_screen_brightness_overridden = true;
    screen_brightness_wake_until_ms = 0;
    screen_brightness_wake_from_print_override = false;
    host_idle_override = false;
    state = print_active_for_leds() ? SideStripState::printing : SideStripState::unknown;
}

bool SideStripHandler::deep_idle() const {
    std::lock_guard lock(mutex);
    return state == SideStripState::off;
}

LightState SideStripHandler::current_light_state() const {
    std::lock_guard lock(mutex);
    // UI/config changes invalidate the chamber output between LED-manager
    // updates. Unknown means "recalculate", not a one-frame deep-idle/off
    // request for the status strip (which would also restart its animation).
    return state == SideStripState::unknown ? resolved_light_state : light_state_for_strip_state(state);
}

bool SideStripHandler::chamber_light_on() const {
    std::lock_guard lock(mutex);
    const auto color = get_color_for_state(state);
    return std::max({ color.r, color.g, color.b, color.w }) > 0;
}

SideStripState SideStripHandler::current_state() const {
    std::lock_guard lock(mutex);
    return state;
}

leds::ColorRGBW SideStripHandler::color() const {
    std::lock_guard lock(mutex);
    const auto color = controller_instance().color();
    if (state == SideStripState::printing && !print_brightness_overridden && get_dimming_enabled() == buddy::DimmingMode::always) {
        return color.clamp(buddy::LightDimmer::instance().brightness(255, buddy::DimDuringAlerts::no));
    }
    return color;
}

uint8_t SideStripHandler::current_brightness() const {
    const auto current = color();
    return std::max({ current.r, current.g, current.b, current.w });
}

uint8_t SideStripHandler::current_chamber_brightness() const {
    bool external_on = false;
#if HAS_I2C_EXPANDER() && BOARD_IS_XBUDDY()
    external_on = external_light_bar::is_on();
#endif
    return rme_light_mode::reported_brightness(current_brightness(), external_on);
}

bool SideStripHandler::is_dimmed() const {
    std::lock_guard lock(mutex);
    return state == SideStripState::dimmed;
}

void SideStripHandler::change_state(SideStripState state) {
    if (state != SideStripState::unknown) {
        resolved_light_state = light_state_for_strip_state(state);
    }
    if (this->state != state) {
        this->state = state;

        uint32_t duration;
        if (state == SideStripState::dimmed || state == SideStripState::idle) {
            duration = 5000;
        } else if (state == SideStripState::custom_color) {
            duration = custom_color->transition_ms;
        } else {
            duration = 500;
        }
        controller_instance().set(get_color_for_state(state), duration);
    }
}

ColorRGBW SideStripHandler::get_color_for_state(SideStripState state) const {
    constexpr auto base_color = has_white_led() ? ColorRGBW(0, 0, 0, 255) : ColorRGBW(255, 255, 255);
    if (print_active_for_leds()) {
        return base_color.clamp(print_chamber_mode.brightness(main_light_state_mask & light_state_bit(LightState::printing), print_brightness_overridden ? print_brightness_override : print_brightness, main_light_state_mask & light_state_bit(LightState::active), max_brightness));
    }
    if (chamber_mode_state.mode >= 0) {
        return base_color.clamp(rme_light_mode::active_profile_brightness(chamber_mode_state.mode, main_light_state_mask & light_state_bit(LightState::active), max_brightness));
    }

    const LightState light_state = light_state_for_strip_state(state);
    if (!(main_light_state_mask & light_state_bit(light_state))) {
        return ColorRGBW();
    }

    switch (state) {
    case SideStripState::unknown:
        return ColorRGBW();
    case SideStripState::off:
        return base_color.clamp(deep_idle_brightness);
    case SideStripState::dimmed:
        return base_color.clamp(get_dimmed_brightness());
    case SideStripState::printing:
        return base_color.clamp(print_active_for_leds() && print_brightness_overridden ? print_brightness_override : print_brightness);
    case SideStripState::active:
        return base_color.clamp(max_brightness);
    case SideStripState::idle:
        return base_color.clamp(max_brightness);
    case SideStripState::custom_color:
        return ColorRGBW(custom_color->color);
    }
    return {};
}

} // namespace leds
