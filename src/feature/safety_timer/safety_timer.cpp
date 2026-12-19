#include "safety_timer.hpp"

#include <marlin_server.hpp>
#include <config_store/store_instance.hpp>
#include <common/marlin_vars.hpp>
#include <option/has_human_interactions.h>
#include <raii/auto_restore.hpp>
#include <bsod/bsod.h>
#include <feature/host_actions.h>
#include <utils/progress.hpp>
#include <fsm/safety_timer_phases.hpp>
#include <module/printcounter.h>
#include <option/has_chamber_api.h>
#include <option/has_htcontroller.h>

#if HAS_CHAMBER_API() && HAS_HTCONTROLLER()
    #include <feature/chamber/chamber.hpp>
#endif

namespace {
void clear_temp_to_display() {
    for (auto tool : PhysicalToolIndex::all()) {
        marlin_server::call_manually::set_temp_to_display(0, tool);
    }
}

void handle_resuming_abort() {
    // Abort right away if not printing
    if (marlin_server::is_printing()) {
        marlin_server::fsm_change(PhaseSafetyTimer::abort_confirm);
        switch (marlin_server::wait_for_response(PhaseSafetyTimer::abort_confirm)) {

        case Response::No:
            return;

        case Response::Abort:
            // Continue aborting
            break;

        default:
            bsod_unreachable();
        }
    }

    marlin_server::print_abort();
    marlin_server::quick_stop();
}

buddy::SafetyTimer::Time clamp_timeout_ms(buddy::SafetyTimer::Time set) {
    return std::min(set, buddy::SafetyTimer::max_configurable_interval);
}

bool print_or_print_pause_active() {
    return marlin_server::is_printing()
        || marlin_server::printer_paused_extended()
        || marlin_server::serial_print_active()
        || print_job_timer.isRunning()
        || print_job_timer.isPaused();
}
} // namespace

namespace buddy {

SafetyTimer &safety_timer() {
    static SafetyTimer instance;
    return instance;
}

SafetyTimer::SafetyTimer()
    : activity_timer_(default_interval)
    , bed_activity_timer_(default_interval) {
}

void SafetyTimer::load_config() {
    if (config_loaded_) {
        return;
    }

    config_loaded_ = true;
    const Time hotend_interval = static_cast<Time>(config_store().hotend_heater_safety_timeout_s.get()) * 1000;
    activity_timer_.set_interval(std::max<Time>(clamp_timeout_ms(hotend_interval), 3000));

    const Time bed_interval = static_cast<Time>(config_store().bed_heater_safety_timeout_s.get()) * 1000;
    if (bed_interval == 0) {
        bed_timer_enabled_ = false;
        bed_activity_timer_.stop();
    } else {
        bed_timer_enabled_ = true;
        bed_activity_timer_.set_interval(std::max<Time>(clamp_timeout_ms(bed_interval), 3000));
        bed_activity_timer_.restart(ticks_ms());
    }
}

void SafetyTimer::set_interval(Time set) {
    config_loaded_ = true;
    const Time interval = std::max<Time>(clamp_timeout_ms(set), 3000);
    activity_timer_.set_interval(interval);
    config_store().hotend_heater_safety_timeout_s.set(static_cast<uint16_t>(interval / 1000));
}

void SafetyTimer::set_bed_interval(Time set) {
    config_loaded_ = true;
    if (set == 0) {
        bed_timer_enabled_ = false;
        bed_activity_timer_.stop();
    } else {
        bed_timer_enabled_ = true;
        set = std::max<Time>(clamp_timeout_ms(set), 3000);
        bed_activity_timer_.set_interval(set);
        bed_activity_timer_.restart(ticks_ms());
    }
    config_store().bed_heater_safety_timeout_s.set(static_cast<uint16_t>(set / 1000));
}

SafetyTimer::NozzleTargetTemperatures SafetyTimer::original_hotend_targets() const {
    if (is_active()) {
        return nozzle_temperatures_to_restore_;
    } else {
        NozzleTargetTemperatures result;
        for (auto tool : PhysicalToolIndex::all()) {
            result[tool] = ::Temperature::degTargetHotend(tool);
        }
        return result;
    }
}

void SafetyTimer::reset_norestore() {
    if (prevent_recursion_) {
        return;
    }

    load_config();

    activity_timer_.restart(ticks_ms());
    if (bed_timer_enabled_) {
        bed_activity_timer_.restart(ticks_ms());
    }
}

void SafetyTimer::reset_restore_nonblocking() {
    if (prevent_recursion_) {
        return;
    }

    reset_norestore();

    marlin_server::clear_warning(WarningType::NozzleTimeout);
    marlin_server::clear_warning(WarningType::HeatersTimeout);

    if (state_ != State::active) {
        // Nothing to restore
        return;
    }

    // recursion_guard must be created AFTER calling reset_norestore, otherwise it would cancel it out
    AutoRestore recursion_guard { prevent_recursion_, true };

    // !!! Set BEFORE setting the target temperatures, otherwise we would get a recursion
    state_ = State::restoring;

    for (auto tool : PhysicalToolIndex::all()) {
        auto &hotend = Hotend::for_tool(tool);
        debug_assert(hotend.nozzle_target_temp() <= 0);

        const auto temp = nozzle_temperatures_to_restore_[tool];
        hotend.set_nozzle_target_temp(temp);
    }
}

void SafetyTimer::reset_restore_blocking() {
    debug_assert(!prevent_recursion_);

    reset_restore_nonblocking();

    if (state() != State::restoring) {
        // Not restoring, do not show the blocking screen
        return;
    }

    if (non_blocking_guard_count_ > 0) {
        // SafetyTimerNonBlockingGuard is active, do not block
        return;
    }

    // Prevent the timer from timing out during the heatup
    SafetyTimerBlocker timer_blocker;

    StrongIndexArray<Hotend::OptionalTemperature, PhysicalToolIndex::count, PhysicalToolIndex, PhysicalToolIndex::to_raw_static> start_temperatures;
    for (auto tool : PhysicalToolIndex::all()) {
        start_temperatures[tool] = Hotend::for_tool(tool).nozzle_temp();
    }

    while (!planner.draining() && state() == State::restoring) {
        float min_progress = 1;
        for (auto tool : PhysicalToolIndex::all()) {
            const auto &hotend = Hotend::for_tool(tool);
            const auto current = hotend.nozzle_temp();
            if (!current.has_value() || !start_temperatures[tool].has_value()) {
                // inactive tool with no current reading shouldn't participate in the resuming progress.
                continue;
            }
            const float hotend_progress = to_normalized_progress(*start_temperatures[tool], hotend.nozzle_target_temp(), *current);
            min_progress = std::min(min_progress, hotend_progress);
        }
        marlin_server::fsm_change(PhaseSafetyTimer::resuming, fsm::serialize_data<float>(min_progress * 100));

        if (marlin_server::get_response_from_phase(PhaseSafetyTimer::resuming) == Response::Abort) {
            handle_resuming_abort();
        }

        idle(true);
    }

    marlin_server::fsm_destroy(ClientFSM::SafetyTimer);
}

void SafetyTimer::trigger() {
    debug_assert(!prevent_recursion_);
    AutoRestore recursion_guard { prevent_recursion_, true };

    if (blocker_count_ > 0) {
        // Never call this when a blocker is active
        bsod_unreachable();
    }

    load_config();

    bool has_anything_to_disable = false;
    for (auto tool : PhysicalToolIndex::all()) {
        has_anything_to_disable |= (Hotend::for_tool(tool).nozzle_target_temp() > 0);
    }

    // Parked tools may retain requested print temperatures even though they
    // cannot heat (INDX). Clearing those targets is normal pause housekeeping,
    // not a heater failure requiring user acknowledgement. Use the physical
    // tool, not a virtual/MMU slot, and snapshot before disabling the heaters.
    const auto selected_tool = PhysicalToolIndex::currently_selected_opt();
    const bool nozzle_heating_disabled = selected_tool.has_value()
        && Hotend::for_tool(*selected_tool).nozzle_target_temp() > 0;

    const bool should_activate = marlin_server::is_processing() || marlin_server::is_printing();
    const bool bed_timeout_expired = bed_timer_enabled_ && bed_activity_timer_.state() == utils::TimerState::finished;

    // We are not somewhere that would need the temperatures to be restored -> disable all heaters and call it a day
    if (!should_activate) {
        state_ = State::idle;

#if PRINTER_IS_PRUSA_iX()
        // On iX, don't turn off the heatbed in Finished state. If the harvester
        // wouldn't harvest the print and the bed would cool down, it'd cause
        // the print to be detached and greatly increase the chance of
        // harvesting failure.
        bool disable_all = (marlin_vars().print_state != marlin_server::State::Finished);
#else
        constexpr bool disable_all = true;
#endif

        const bool bed_heating_disabled = disable_all && bed_timeout_expired && ::Temperature::degTargetBed() > 0;
        has_anything_to_disable |= bed_heating_disabled;

#if HAS_CHAMBER_API() && HAS_HTCONTROLLER()
        // Keep the upstream idle shutdown independent of RME's optional bed timer.
        // The stored target decides, not the heating capability or the backend: a fault or a lost
        // controller keeps the target, and a controller that is back resumes the heating unattended.
        // With the HT controller, only its backend acts on a chamber target.
        const bool disable_chamber = disable_all && chamber().target_temperature().has_value();
        has_anything_to_disable |= disable_chamber;
#else
        constexpr bool disable_chamber = false;
#endif

        if (has_anything_to_disable) {
#ifdef ACTION_ON_SAFETY_TIMER_EXPIRED
            if (nozzle_heating_disabled || bed_heating_disabled || disable_chamber) {
                host_action_safety_timer_expired();
            }
#endif

#if HAS_CHAMBER_API() && HAS_HTCONTROLLER()
            if (disable_chamber) {
                // The recursion guard keeps this from restarting the expired timer.
                chamber().set_target_temperature(std::nullopt);
            }
#endif
            if (disable_all && bed_timeout_expired) {
                ::Temperature::disable_all_heaters();
                bed_activity_timer_.stop();
            } else {
                ::Temperature::disable_hotend();
            }
#if HAS_HUMAN_INTERACTIONS()
            if (bed_heating_disabled || disable_chamber) {
                marlin_server::set_warning(WarningType::HeatersTimeout);
            } else if (nozzle_heating_disabled) {
                marlin_server::set_warning(WarningType::NozzleTimeout);
            }
#endif
            activity_timer_.stop();
            clear_temp_to_display();
        }
        return;
    }

    if (!has_anything_to_disable) {
        return;
    }

    if (state_ == State::active) {
        // We should NEVER get to the state where we have heaters on when the SafetyTimer is marked as active.
        // setTargetHotend HAS to reset the safety timer before changing target temps
        bsod_unreachable();
    }

    state_ = State::active;
    activity_timer_.stop();

    for (auto tool : PhysicalToolIndex::all()) {
        nozzle_temperatures_to_restore_[tool] = Hotend::for_tool(tool).nozzle_target_temp();
    }

#ifdef ACTION_ON_SAFETY_TIMER_EXPIRED
    if (nozzle_heating_disabled) {
        host_action_safety_timer_expired();
    }
#endif

    ::Temperature::disable_hotend();
    clear_temp_to_display();
#if HAS_HUMAN_INTERACTIONS()
    if (nozzle_heating_disabled) {
        marlin_server::set_warning(WarningType::NozzleTimeout);
    }
#endif
}

void SafetyTimer::step() {
    debug_assert(!prevent_recursion_);
    load_config();

    const auto now = ticks_ms();

    // Doing any motor movement resets the activity timer
    if (planner.busy()) {
        activity_timer_.restart(now);
        if (bed_timer_enabled_) {
            bed_activity_timer_.restart(now);
        }
    }

    // Never let an active print or manual-intervention print pause time out the bed heater.
    if (bed_timer_enabled_ && print_or_print_pause_active()) {
        bed_activity_timer_.restart(now);
    }

    // Note: If someone re-enables heaters, the SafetyTimer should get reset, so we don't need to disable the heaters continuously
    const bool hotend_timer_expired = activity_timer_.check(now);
    const bool bed_timer_expired = bed_timer_enabled_ && bed_activity_timer_.check(now);
    if ((hotend_timer_expired || bed_timer_expired) && blocker_count_ == 0) {
        trigger();
    }

    if (state_ == State::restoring && ::Temperature::are_hotend_temperatures_reached(::Temperature::RequireCooling::all_tools)) {
        state_ = State::idle;
    }
}

SafetyTimerBlocker::SafetyTimerBlocker() {
    auto &st = safety_timer();
    st.blocker_count_++;

    // Ensure that the SafetyTimer is not already active
    st.reset_restore_nonblocking();

    // Check for overflows
    debug_assert(st.blocker_count_ > 0);
}

SafetyTimerBlocker::~SafetyTimerBlocker() {
    auto &st = safety_timer();

    // One last kick when we're exiting - SafetyTimerBlocker is considered an activity
    // This is very important. If the timer times out inside a blocker, it needs to get restarted,
    // otherwise it would get stuck in a finished state
    st.reset_restore_nonblocking();

    debug_assert(st.blocker_count_ > 0);
    st.blocker_count_--;
}

SafetyTimerNonBlockingGuard::SafetyTimerNonBlockingGuard() {
    auto &st = safety_timer();
    st.non_blocking_guard_count_++;
    debug_assert(st.non_blocking_guard_count_ > 0);
}

SafetyTimerNonBlockingGuard::~SafetyTimerNonBlockingGuard() {
    auto &st = safety_timer();
    debug_assert(st.non_blocking_guard_count_ > 0);
    st.non_blocking_guard_count_--;
}

} // namespace buddy
