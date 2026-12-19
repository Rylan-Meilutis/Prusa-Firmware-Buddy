#include "chamber.hpp"

#include <algorithm>
#include <bsod/bsod.h>
#include <cmath>
#include <config_store/store_instance.hpp>
#include <marlin_server.hpp>
#include <marlin_server_shared.h>
#include <common/extended_printer_type.hpp>
#include <option/has_chamber_vents.h>
#include <option/has_puppy_modularbed.h>
#include <option/has_xbuddy_extension.h>
#include <feature/safety_timer/safety_timer.hpp>
#include <feature/chamber/heating_policy.hpp>
#include <module/temperature.h>
#include <logging/log.hpp>
#include "chamber_enums.hpp"

#if HAS_BED_FAN()
    #include <feature/bed_fan/controller.hpp>
#endif

#if HAS_CHAMBER_VENTS()
    #include <marlin_stubs/feature/automatic_chamber_vents/automatic_chamber_vents.hpp>
#endif

#if XL_ENCLOSURE_SUPPORT()
    #include <hw/xl/xl_enclosure.hpp>
#endif

#if HAS_XBUDDY_EXTENSION()
    #include <feature/xbuddy_extension/xbuddy_extension.hpp>
#endif

#if HAS_HTCONTROLLER()
    #include "xl_chamber_cooling.hpp"
    #include <common/timing.h>
    #include <module/motion.h>
    #include <module/temperature.h>
    #include <puppies/htcontroller.hpp>
#endif

#if HAS_PUPPY_MODULARBED()
    #include <puppies/modular_bed.hpp>
#endif
static_assert(!HAS_HTCONTROLLER() || HAS_PUPPY_MODULARBED(), "The HT controller backend drives the modular bed flags");

#if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
    #define HAS_CHAMBER_TEMPERATURE_THERMISTOR_POSITION_OFFSET() 1
#elif PRINTER_IS_PRUSA_XL()
    #define HAS_CHAMBER_TEMPERATURE_THERMISTOR_POSITION_OFFSET() 0
#else
    #error
#endif

#if HAS_CHAMBER_TEMPERATURE_THERMISTOR_POSITION_OFFSET()
    #include <Configuration.h>
#endif

#if PRINTER_IS_PRUSA_COREONE()
namespace {
constexpr buddy::Temperature chamber_maxtemp = 60;
constexpr buddy::Temperature chamber_maxtemp_safety_margin = 5;
} // namespace
#elif PRINTER_IS_PRUSA_COREONEL()
namespace {
constexpr buddy::Temperature chamber_maxtemp = 65;
constexpr buddy::Temperature chamber_maxtemp_safety_margin = 5;
} // namespace
#elif PRINTER_IS_PRUSA_XL()
    #if HAS_HTCONTROLLER()
namespace {
static_assert(htcontroller::modbus::chamber_target_temp_max % 10 == 0);
/// The HT controller refuses chamber targets above this
constexpr buddy::Temperature htcontroller_chamber_maxtemp = htcontroller::modbus::chamber_target_temp_max / 10;
/// The HT controller limits the heater power itself
constexpr uint8_t htcontroller_heater_pwm_max = 255;
/// A heater duty reported with no target sent counts as heating on its own only after this long. The status is
/// refreshed every 250 ms and a regular stop shows one stale read, more with a retry on the bus.
constexpr uint32_t htc_unbidden_hold_ms = 2000;
} // namespace
    #endif
#else
    #error
#endif

#if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
namespace {
constexpr uint8_t chamber_heating_print_fan_pwm = 76; // 30%, enough to mix air without excessive nozzle cooling

    #if HAS_BED_FAN()
constexpr uint8_t chamber_heating_bed_fan_pwm = 128;
std::optional<bed_fan::Controller::Mode> previous_bed_fan_mode;
    #endif
} // namespace
#endif

#if HAS_CHAMBER_VENTS()
namespace {
bool selected_core_one_plus() {
    #if PRINTER_IS_PRUSA_COREONEL()
    return true;
    #elif PRINTER_IS_PRUSA_COREONE() && HAS_EXTENDED_PRINTER_TYPE()
    const auto index = config_store().extended_printer_type.get();
    return index < extended_printer_type_model.size() && extended_printer_type_model[index] == PrinterModel::coreoneplus;
    #else
    return false;
    #endif
}
} // namespace
#endif

#if HAS_HTCONTROLLER()
LOG_COMPONENT_REF(MarlinServer);
#endif

namespace buddy {

Chamber &chamber() {
    static Chamber instance;
    return instance;
}

void Chamber::step() {
    debug_assert(osThreadGetId() == marlin_server::server_task);

    std::lock_guard _lg(mutex_);

#if HAS_HTCONTROLLER()
    if (backend() == Backend::htcontroller) {
        step_htcontroller_nolock();
    } else
#endif
    {
#if HAS_HTCONTROLLER()
        // A lost controller keeps the whole-bed mode for the rest of the print; released once the printer is idle
        if (!marlin_server::is_printing()) {
            heat_whole_bed_ = false;
        }
        htc_was_away_ = true;
        // Only the controller's fans blow over the bed. A lost controller must not leave the flag set.
        puppies::modular_bed.set_chamber_airflow_active(false);
#endif
#if XL_ENCLOSURE_SUPPORT()
        thermistor_temperature_ = xl_enclosure.get_enclosure_temperature();

#elif HAS_XBUDDY_EXTENSION()
        // Dummy, untested implementation.
        thermistor_temperature_ = xbuddy_extension().chamber_temperature();
#endif
    }

#if HAS_PUPPY_MODULARBED()
    // The bed regulators and checks relate to the chamber air, whichever backend reads it
    puppies::modular_bed.set_chamber_temperature(thermistor_temperature_);
#endif

#if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
    auto control_temperature = thermistor_temperature_;
    const auto bed_temperature = thermalManager.degBed();
    static constexpr Temperature compensation_min_temp = 20.f;
    if (control_temperature.has_value() && bed_temperature > *control_temperature && *control_temperature > compensation_min_temp) {
        static constexpr Temperature bed_max = BED_MAXTEMP - BED_MAXTEMP_SAFETY_MARGIN;
    #if PRINTER_IS_PRUSA_COREONEL()
        static constexpr Temperature compensation = 8.f / ((bed_max - compensation_min_temp) * std::sqrt(chamber_maxtemp - compensation_min_temp));
    #else
        static constexpr Temperature compensation = 6.f / ((bed_max - compensation_min_temp) * std::sqrt(chamber_maxtemp - compensation_min_temp));
    #endif
        control_temperature = *control_temperature
            + compensation * (bed_temperature - *control_temperature) * std::sqrt(*control_temperature - compensation_min_temp);
    }
    if (const auto bed_target = idle_bed_assist_.update(control_temperature, target_temperature_,
            marlin_server::is_printing(), thermalManager.degTargetBed(), BED_MAXTEMP - BED_MAXTEMP_SAFETY_MARGIN)) {
        thermalManager.setTargetBed(*bed_target, true);
    }
    const bool should_assist = chamber_heating::should_assist(
        control_temperature, target_temperature_, marlin_server::is_printing(), heating_wait_active_);

    if (should_assist && !heating_assist_active_) {
        heating_assist_previous_print_fan_ = thermalManager.get_print_fan_speed();
        heating_assist_active_ = true;
    #if HAS_BED_FAN()
        previous_bed_fan_mode = bed_fan::controller().get_mode();
        bed_fan::controller().set_mode(bed_fan::Controller::ManualMode { .pwm = chamber_heating_bed_fan_pwm });
    #endif
    }

    if (should_assist) {
        // During printing, circulate only the independently configured bed
        // heat (M191 exception). Idle bed assistance above never owns a print.
        const auto fan_pwm = thermalManager.get_print_fan_speed();
        if (heating_assist_applied_print_fan_ != 0 && fan_pwm != heating_assist_applied_print_fan_) {
            heating_assist_previous_print_fan_ = fan_pwm;
        }
        heating_assist_applied_print_fan_ = heating_assist_print_fan_override_.value_or(
            chamber_heating::assisted_output(heating_assist_previous_print_fan_, chamber_heating_print_fan_pwm));
        if (fan_pwm != heating_assist_applied_print_fan_) {
            thermalManager.set_print_fan_speed(heating_assist_applied_print_fan_);
        }
    } else if (heating_assist_active_) {
        if (thermalManager.get_print_fan_speed() == heating_assist_applied_print_fan_) {
            thermalManager.set_print_fan_speed(heating_assist_previous_print_fan_);
        }
    #if HAS_BED_FAN()
        if (previous_bed_fan_mode.has_value()) {
            bed_fan::controller().set_mode(*previous_bed_fan_mode);
            previous_bed_fan_mode.reset();
        }
    #endif
        heating_assist_active_ = false;
        heating_assist_applied_print_fan_ = 0;
        heating_assist_print_fan_override_.reset();
    }
#endif

    METRIC_DEF(metric_chamber_temp, "chamber_temp", METRIC_VALUE_FLOAT, 1000, METRIC_ENABLED);
    if (thermistor_temperature_.has_value()) {
        metric_record_float(&metric_chamber_temp, thermistor_temperature_.value());
    } else {
        metric_record_float(&metric_chamber_temp, NAN);
    }
}

#if HAS_HTCONTROLLER()
void Chamber::step_htcontroller_nolock() {
    const uint32_t now = ticks_ms();
    if (ticks_diff(now, htcontroller_last_step_ms_) < static_cast<int32_t>(htcontroller_step_period_ms)) {
        return;
    }
    htcontroller_last_step_ms_ = now;

    const auto status = puppies::htcontroller.get_status();
    // The controller adds a share of the bed's rise to its thermistor and regulates that value
    thermistor_temperature_ = status.has_value() ? status->chamber_temp_corrected : std::nullopt;
    // A lost controller keeps the last fault state: that is the not-responding case, not a fault
    using HeaterFault = puppies::HtController::HeaterFault;
    const HeaterFault heater_fault = puppies::htcontroller.heater_fault();
    htc_latched_ = heater_fault == HeaterFault::latched;

    // Low targets are reached by the enclosure fan. The overheating protection and a latched fault hold the heater
    // off: the controller gets no target and its fans run their afterrun. The target stays stored for a reset
    // controller to resume. A retry fault keeps the target, so the controller can retry.
    const auto mode = XlChamberCooling::mode(target_temperature_);
    const bool heat = mode == XlChamberCooling::Mode::heating && xl_enclosure.chamber_alarm_free() && !htc_latched_;
    const auto heater_target = heat ? target_temperature_ : std::nullopt;
    puppies::htcontroller.set_heater_pwm_max(htcontroller_heater_pwm_max);
    puppies::htcontroller.set_chamber_target_temperature(heater_target);

    const bool returned = htc_was_away_ && status.has_value();
    if (returned) {
        htc_was_away_ = false;
        // Nothing is known about the retries of a controller that was away
        htc_retry_latch_.controller_returned();
    }
    const bool was_exhausted = htc_retry_latch_.exhausted();
    const uint8_t was_failed = htc_retry_latch_.failed();
    htc_retry_latch_.update(heater_fault == HeaterFault::retrying, heater_target.has_value(), now);
    if (htc_retry_latch_.failed() > was_failed) {
        log_warning(MarlinServer, "HT controller retry fault %u of %u", htc_retry_latch_.failed(), htc_retry_latch_config.max_failed);
    } else if (was_failed > 0 && htc_retry_latch_.failed() == 0) {
        log_info(MarlinServer, "HT controller retry worked");
    }
    if (htc_retry_latch_.exhausted() && !was_exhausted) {
        log_error(MarlinServer, "HT controller retries keep failing, heater held");
    }
    htc_heater_held_ = htc_latched_ || (puppies::htcontroller.fault_flags() & htcontroller::modbus::fault_held_mask) != 0
        || htc_retry_latch_.exhausted();
    // A fault still there when the controller answers again is shown again, also after the user has closed the
    // dialog: a power cycle of the heater unit did not help. Once per return of the controller.
    if (returned) {
        if (htc_latched_) {
            marlin_server::set_warning(WarningType::HtControllerHeaterFault);
        }
        if ((puppies::htcontroller.fault_flags() & (htcontroller::modbus::fault_sensor | htcontroller::modbus::fault_reference)) != 0) {
            marlin_server::set_warning(WarningType::HtControllerSensorFault);
        }
    }
    puppies::htcontroller.set_bed_target_temperature(static_cast<float>(thermalManager.degTargetBed()));
    puppies::htcontroller.set_bed_temperature(thermalManager.degBed());
    puppies::htcontroller.set_bed_z_position(current_position.z);

    // A heater duty reported while no target is sent is not our command. The controller's heating has come loose
    // from the command, or it holds another command. Nothing more can be sent from here, so the user gets the heater
    // fault warning. It stays until dismissed. The controller's own heater fault raises the same warning, so it also
    // goes when that fault clears.
    if (status.has_value() && !heater_target.has_value() && status->heater_pwm > 0) {
        if (!htc_unbidden_since_ms_.has_value()) {
            htc_unbidden_since_ms_ = now;
        } else if (!htc_unbidden_reported_ && ticks_diff(now, *htc_unbidden_since_ms_) >= static_cast<int32_t>(htc_unbidden_hold_ms)) {
            htc_unbidden_reported_ = true;
            log_error(MarlinServer, "HT controller reports heater duty %u with no target sent", static_cast<unsigned>(status->heater_pwm));
            marlin_server::set_warning(WarningType::HtControllerHeaterFault);
        }
    } else {
        htc_unbidden_since_ms_.reset();
        htc_unbidden_reported_ = false;
    }

    // A target dropped mid-print, by a latched fault or the overheating protection, keeps the whole-bed mode until
    // the print ends. The outer bedlets do not cool down under a running print.
    heat_whole_bed_ = heater_target.has_value() || (heat_whole_bed_ && marlin_server::is_printing());

    // The heater fans cool the nearest bedlets, so the bed relaxes its checks while they spin, as for the print fan.
    // The enclosure fan exhausts at the top: its draft over the bed is slow and even, the chamber temperature shows it.
    const bool heater_airflow = status.has_value() && std::ranges::any_of(status->fan_rpm, [](uint16_t rpm) { return rpm > 0; });
    puppies::modular_bed.set_chamber_airflow_active(heater_airflow);

    METRIC_DEF(metric_htc_target, "htc_ttemp", METRIC_VALUE_FLOAT, 1000, METRIC_DISABLED);
    metric_record_float(&metric_htc_target, heater_target.value_or(NAN));

    if (!status.has_value()) {
        return;
    }
    // A custom metric value holds 47 characters, so the status uses three data points
    METRIC_DEF(metric_htc_heater, "htc_heater", METRIC_VALUE_CUSTOM, 1000, METRIC_ENABLED);
    metric_record_custom(&metric_htc_heater, " pwm=%ui,duty=%.3f,ma=%ui,peak=%ui",
        static_cast<unsigned>(status->heater_pwm), static_cast<double>(status->heater_avg_power),
        static_cast<unsigned>(status->heater_avg_current_ma), static_cast<unsigned>(status->heater_peak_current_ma));
    METRIC_DEF(metric_htc_state, "htc_state", METRIC_VALUE_CUSTOM, 1000, METRIC_ENABLED);
    metric_record_custom(&metric_htc_state, " faults=%ui,mode=%ui",
        static_cast<unsigned>(status->fault_flags), static_cast<unsigned>(mode));
    METRIC_DEF(metric_htc_fans, "htc_fans", METRIC_VALUE_CUSTOM, 1000, METRIC_ENABLED);
    metric_record_custom(&metric_htc_fans, " rpm0=%ui,rpm1=%ui,pwm0=%ui,pwm1=%ui",
        static_cast<unsigned>(status->fan_rpm[0]), static_cast<unsigned>(status->fan_rpm[1]),
        static_cast<unsigned>(status->fan_pwm_applied[0]), static_cast<unsigned>(status->fan_pwm_applied[1]));
    METRIC_DEF(metric_htc_chamber_raw, "htc_chamber_raw", METRIC_VALUE_FLOAT, 1000, METRIC_DISABLED);
    metric_record_float(&metric_htc_chamber_raw, status->chamber_temp.value_or(NAN));
    METRIC_DEF(metric_htc_outlet, "htc_outlet_temp", METRIC_VALUE_FLOAT, 1000, METRIC_DISABLED);
    metric_record_float(&metric_htc_outlet, status->outlet_temp.value_or(NAN));
    METRIC_DEF(metric_htc_ribs, "htc_ribs_temp", METRIC_VALUE_FLOAT, 1000, METRIC_DISABLED);
    metric_record_float(&metric_htc_ribs, status->ribs_temp.value_or(NAN));
}
#endif

Chamber::Capabilities Chamber::capabilities_nolock() const {
    switch (backend()) {

#if HAS_HTCONTROLLER()
    case Backend::htcontroller:
        return Capabilities {
            .temperature_reporting = true,
            // The chamber has a heater, also while a fault holds it. A target set meanwhile is kept for later.
            .heating = true,
            .cooling = xl_enclosure.is_active() && !xl_enclosure.fan_target_pwm().has_value(),
            .always_show_temperature_control = true,
            .max_temp = htcontroller_chamber_maxtemp,
        };
#endif

#if XL_ENCLOSURE_SUPPORT()
    case Backend::xl_enclosure:
        return Capabilities {
            .temperature_reporting = true,
        };
#endif

#if HAS_XBUDDY_EXTENSION()
    case Backend::xbuddy_extension:
        return Capabilities {
            .temperature_reporting = true,
    #if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
            .heating = true,
    #endif
            .cooling = xbuddy_extension().can_auto_cool(),
            // Always show temperature control menu items, even if auto cooling is disabled
                .always_show_temperature_control = true,

    #if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
            .max_temp = { chamber_maxtemp - chamber_maxtemp_safety_margin },
    #endif
        };
#endif

    case Backend::none:
        return Capabilities {};
    }
    bsod_unreachable();
}

void Chamber::set_heating_wait_active(bool active) {
    debug_assert(marlin_server::is_marlin_server_thread());
    std::lock_guard _lg(mutex_);
#if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
    heating_wait_active_ = active;
#else
    (void)active;
#endif
}

Chamber::Capabilities Chamber::capabilities() const {
    std::lock_guard _lg(mutex_);

    return capabilities_nolock();
}

bool Chamber::heater_held() const {
#if HAS_HTCONTROLLER()
    std::lock_guard _lg(mutex_);
    // A lost controller keeps its last fault state, but it is not the backend then
    return backend() == Backend::htcontroller && htc_heater_held_;
#else
    return false;
#endif
}

bool Chamber::heating_requested() const {
#if HAS_HTCONTROLLER()
    std::lock_guard _lg(mutex_);
    // Not backend(): it does not count a lost controller
    return puppies::htcontroller.get_presence() != puppies::HtController::Presence::absent
        && XlChamberCooling::mode(target_temperature_) == XlChamberCooling::Mode::heating;
#else
    return false;
#endif
}

#if HAS_HTCONTROLLER()
bool Chamber::heater_fault_reported() const {
    std::lock_guard _lg(mutex_);
    return heater_fault_reported_nolock();
}

bool Chamber::heater_fault_reported_nolock() const {
    return htc_latched_ || htc_retry_latch_.exhausted();
}
#endif

Chamber::Backend Chamber::fan_backend() const {
    const Backend current = backend();
#if HAS_HTCONTROLLER()
    if (current == Backend::htcontroller) {
        return xl_enclosure.is_enabled() ? Backend::xl_enclosure : Backend::none;
    }
#endif
    return current;
}

Chamber::Backend Chamber::backend() const {
#if HAS_HTCONTROLLER()
    if (puppies::htcontroller.is_enabled()) {
        return Backend::htcontroller;
    }
#endif

#if XL_ENCLOSURE_SUPPORT()
    if (xl_enclosure.is_enabled()) {
        return Backend::xl_enclosure;
    }
#endif

#if HAS_XBUDDY_EXTENSION()
    if (xbuddy_extension().status() != XBuddyExtension::Status::disabled) {
        return Backend::xbuddy_extension;
    }
#endif

    return Backend::none;
}

std::optional<Temperature> Chamber::current_temperature() const {
    const auto chamber_tempearture = thermistor_temperature();
#if HAS_CHAMBER_TEMPERATURE_THERMISTOR_POSITION_OFFSET()
    #if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
    const auto bed_temperature = thermalManager.degBed();
    static constexpr Temperature min_temp = 20.f;
    if (chamber_tempearture.has_value() && bed_temperature > *chamber_tempearture && *chamber_tempearture > min_temp) {
        static constexpr Temperature bed_max = BED_MAXTEMP - BED_MAXTEMP_SAFETY_MARGIN;
        static constexpr Temperature chamber_max = chamber_maxtemp;
        #if PRINTER_IS_PRUSA_COREONEL()
        static constexpr Temperature offset = 8.f / ((bed_max - min_temp) * std::sqrt(chamber_max - min_temp));
        #else
        static constexpr Temperature offset = 6.f / ((bed_max - min_temp) * std::sqrt(chamber_max - min_temp));
        #endif
        return chamber_tempearture.value() + offset * (bed_temperature - chamber_tempearture.value()) * std::sqrt(chamber_tempearture.value() - min_temp);
    }
    #else
        #error
    #endif
#endif
    return chamber_tempearture;
}

std::optional<Temperature> Chamber::thermistor_temperature() const {
    std::lock_guard _lg(mutex_);
    return thermistor_temperature_;
}

std::optional<Temperature> Chamber::target_temperature() const {
    std::lock_guard _lg(mutex_);
    return target_temperature_;
}

std::optional<Temperature> Chamber::effective_target_temperature() const {
    std::lock_guard _lg(mutex_);
    return capabilities_nolock().temperature_control_at_this_moment() ? target_temperature_ : std::nullopt;
}

void Chamber::set_print_fan_override(uint8_t pwm) {
    debug_assert(marlin_server::is_marlin_server_thread());
    std::lock_guard _lg(mutex_);
#if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
    if (target_temperature_.value_or(0) > 0) {
        heating_assist_print_fan_override_ = pwm;
    }
#endif
    thermalManager.set_print_fan_speed(pwm);
}

std::optional<Temperature> Chamber::set_target_temperature(std::optional<Temperature> target) {
    debug_assert(marlin_server::is_marlin_server_thread());

    // Wake up heaters if they are timed out
    buddy::safety_timer().reset_restore_nonblocking();

    std::lock_guard _lg(mutex_);
#if HAS_HTCONTROLLER()
    const auto previous_target = target_temperature_;
#endif
    target_temperature_ = target;
#if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
    idle_bed_assist_.request();
#endif

    const auto max_temp = capabilities_nolock().max_temp;
    if (max_temp.has_value() && target_temperature_.has_value()) {
        target_temperature_ = std::min(*target_temperature_, *max_temp);
    }

#if HAS_HTCONTROLLER()
    if (target_temperature_ != previous_target) {
        htc_retry_latch_.target_changed();
    }
    // A target on a faulted heater shows the fault again, also after the user has closed the dialog
    if (target_temperature_.has_value() && backend() == Backend::htcontroller && heater_fault_reported_nolock()) {
        marlin_server::set_warning(WarningType::HtControllerHeaterFault);
    }
#endif

    METRIC_DEF(metric_chamber_ttemp, "chamber_ttemp", METRIC_VALUE_FLOAT, 1000, METRIC_DISABLED);
    metric_record_float(&metric_chamber_ttemp, target_temperature_.value_or(NAN));

    return target_temperature_;
}

void Chamber::bed_target_overridden() {
#if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
    std::lock_guard _lg(mutex_);
    idle_bed_assist_.override_bed();
#endif
}

void Chamber::reset() {
    std::lock_guard _lg(mutex_);
    target_temperature_ = std::nullopt;
#if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
    heating_assist_print_fan_override_.reset();
#endif

#if HAS_HTCONTROLLER()
    htc_retry_latch_.target_changed();
#endif

#if XL_ENCLOSURE_SUPPORT()
    xl_enclosure.set_fan_target_pwm(pwm_auto);
#endif

#if HAS_XBUDDY_EXTENSION()
    xbuddy_extension().set_fan_target_pwm(XBuddyExtension::Fan::cooling_fan_1, pwm_auto);
    xbuddy_extension().set_fan_target_pwm(XBuddyExtension::Fan::filtration_fan, pwm_auto);
#endif

#if HAS_HTCONTROLLER()
    set_heater_fan_pwm(pwm_auto);
#endif
}

#if HAS_HTCONTROLLER()
void Chamber::set_heater_fan_pwm(PWM255OrAuto pwm) {
    for (size_t i = 0; i < htcontroller::modbus::fan_count; ++i) {
        puppies::htcontroller.set_fan_pwm(i, pwm);
    }
}

bool Chamber::requests_entire_bed_heating() const {
    std::lock_guard _lg(mutex_);
    return heat_whole_bed_;
}

PWM255OrAuto Chamber::heater_fan_pwm() const {
    // Both fans are always set together, the first one represents them
    return puppies::htcontroller.fan_pwm(0);
}
#endif

#if HAS_CHAMBER_VENTS()
void Chamber::manage_ventilation_state(std::optional<Temperature> fil_target, bool serial_print, bool has_explicit_vent_gcode) {
    const auto control_state = config_store().get_vent_control();
    if (control_state == VentControl::off || !fil_target.has_value()) {
        return;
    }

    const bool core_one_plus = selected_core_one_plus();

    // A serial host is responsible for issuing explicit vent commands because
    // the streamed print does not provide a reliable filament selection here.
    // For file prints, an explicit command in the scanned start G-code takes
    // precedence over Core One Plus filament-derived automatic movement.
    if (serial_print || (core_one_plus && control_state == VentControl::automatic && has_explicit_vent_gcode)) {
        return;
    }

    constexpr uint8_t temp_limit = 45; // Limit for closed grills is chamber max temperature of PETG
    const auto target_state = (fil_target.value() > temp_limit) ? VentState::closed : VentState::open;

    if (vent_state_ == target_state) {
        // Vents at the correct position
        return;
    }

    switch (control_state) {

    case VentControl::off:
        return;

    case VentControl::automatic:
        automatic_chamber_vents::execute_control(target_state);
        break;

    case VentControl::manual:
        if (target_state == VentState::open && core_one_plus) {
            vent_state_ = target_state;
            return;
        }
        marlin_server::set_warning(target_state == VentState::open ? WarningType::OpenChamberVents : WarningType::CloseChamberVents);
        vent_state_ = target_state;
        break;
    }
}

void Chamber::close_vents_after_print() {
    if (vent_state_ != VentState::open) {
        return;
    }

    if (config_store().get_vent_control() != VentControl::automatic) {
        return;
    }

    automatic_chamber_vents::execute_control(VentState::closed);
}
#endif

} // namespace buddy
