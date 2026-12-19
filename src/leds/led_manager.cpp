#include "leds/led_manager.hpp"
#include "display.hpp"
#include "led_lcd_cs_selector.hpp"

#include <leds/status_leds_handler.hpp>
#include <marlin_server.hpp>
#include <marlin_vars.hpp>
#include "neopixel.hpp"
#include <option/has_leds.h>
#include <option/has_side_leds.h>
#include <device/peripherals.hpp>
#include <leds/light_state.hpp>
#include <guiconfig/guiconfig.h>
#if HAS_ST7789_DISPLAY()
    #include <st7789v.hpp>
#endif
#if HAS_ILI9488_DISPLAY()
    #include <ili9488.hpp>
#endif
#include <config_store/store_instance.hpp>
#include <tasks.hpp>
#include <warning_type.hpp>
#include <guiconfig/guiconfig.h>
#include <option/has_light_dimming.h>

#include <algorithm>
#include <cmath>

#if HAS_ILI9488_DISPLAY()
    #include "hw_configuration.hpp"
    #include "ili9488.hpp"
#endif

#if HAS_LIGHT_DIMMING()
    #include <feature/activity_tracker/activity_tracker.hpp>
    #include <feature/light_dimming/light_dimmer.hpp>
#endif

#if HAS_SIDE_LEDS()
    #include "leds/side_strip_handler.hpp"
#endif

#include <option/has_door_sensor.h>
#if HAS_DOOR_SENSOR()
    #include <buddy/door_sensor.hpp>
#endif
#include <option/has_chamber_filtration_api.h>
#if HAS_CHAMBER_FILTRATION_API()
    #include <feature/chamber_filtration/chamber_filtration.hpp>
#endif

#include <option/has_xbuddy_extension.h>
#if HAS_XBUDDY_EXTENSION()
    #include <feature/xbuddy_extension/xbuddy_extension.hpp>
#endif
#include <option/xbuddy_extension_variant.h>
#include <option/has_i2c_expander.h>
#if HAS_I2C_EXPANDER() && BOARD_IS_XBUDDY()
    #include <leds/external_light_bar.hpp>
#endif

#if XBUDDY_EXTENSION_VARIANT_IS_iX()
    #include "leds/afs_design_strip_handler.hpp"
#endif

#include <option/has_ac_controller.h>
#if HAS_AC_CONTROLLER()
    #include <leds/ac_controller_leds_handler.hpp>
#endif

#if HAS_SIDE_LEDS()
namespace {

struct ChamberDoorLedState {
    bool open;
    uint16_t raw_data;
};

ChamberDoorLedState chamber_door_state_for_leds() {
    #if HAS_DOOR_SENSOR()
    // Deliberately read the raw door sensor state here, independent from the UI
    // safety toggle that controls whether an open door pauses/stops printing.
    const auto detailed_state = buddy::door_sensor().detailed_state();
    return {
        detailed_state.state == buddy::DoorSensor::State::door_open,
        detailed_state.raw_data,
    };
    #else
    return { false, 0 };
    #endif
}

    #if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
void acknowledge_aborted_after_door_cycle(bool door_open) {
    static bool aborted_seen_door_open = false;

    if (marlin_vars().print_state != marlin_server::State::Aborted) {
        aborted_seen_door_open = false;
        return;
    }

    if (door_open) {
        aborted_seen_door_open = true;
    } else if (aborted_seen_door_open) {
        leds::StatusLedsHandler::instance().acknowledge_aborted();
        aborted_seen_door_open = false;
    }
}

    #endif

} // namespace
#endif

#include <option/xl_enclosure_support.h>
#if XL_ENCLOSURE_SUPPORT()
    #include <CFanCtlEnclosure.hpp>
    #include <fanctl.hpp>
#endif

#include <option/has_indx.h>
#if HAS_INDX()
    #include <feature/indx_head_leds/indx_head_leds.hpp>
#endif

extern osThreadId displayTaskHandle;

static constexpr uint32_t screen_brightness_wake_ms = 30000;

static uint8_t active_screen_brightness() {
    return leds::clamp_screen_brightness(
        leds::LightState::active,
        (config_store().screen_brightness_by_state.get() >> leds::light_state_shift(leds::LightState::active)) & 0xff);
}

using StatusLeds = neopixel::LedsSPI10M5Hz<4, GuiLedsWriter::write>;

static StatusLeds &get_status_leds() {
    static StatusLeds ret;
    return ret;
}

#if HAS_SIDE_LEDS()
    #if defined(UNITTESTS)
        // #error dead code found by automatic analyses (see BFW-5461)
        #define HAS_SIDE_LED_DRIVER() 0
    #elif PRINTER_IS_PRUSA_XL()
        #define HAS_SIDE_LED_DRIVER() 1
static constexpr size_t side_led_driver_count = 2;
    #elif PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
        #define HAS_SIDE_LED_DRIVER() 0
    #else
        #error "Not defined for this printer."
    #endif

    #if HAS_SIDE_LED_DRIVER()
using SideLeds = neopixel::LedsSPI10M5Hz<side_led_driver_count, SideStripWriter::write>;

static SideLeds &get_side_leds() {
    static SideLeds ret;
    return ret;
}
    #endif // HAS_SIDE_LED_DRIVER
#else
    #define HAS_SIDE_LED_DRIVER() 0
#endif // HAS_SIDE_LEDS

namespace leds {

#if !HAS_SIDE_LEDS()
static bool guided_activity_active() {
    const auto state = marlin_vars().print_state.get();
    const bool result_screen = state == marlin_server::State::Finished
        || state == marlin_server::State::Aborted
        || state == marlin_server::State::Idle
        || state == marlin_server::State::Exit;
    return marlin_vars().peek_fsm_states([result_screen](const fsm::States &states) {
        for (size_t index = 0; index < static_cast<size_t>(ClientFSM::_count); ++index) {
            const auto type = static_cast<ClientFSM>(index);
            const auto &data = states[type];
            if (!data || (result_screen && (type == ClientFSM::Printing || type == ClientFSM::Serial_printing))) {
                continue;
            }
            if (type == ClientFSM::Warning) {
                const auto warning = static_cast<WarningType>(data->GetData()[0]);
                if (warning == WarningType::NozzleTimeout || warning == WarningType::HeatersTimeout) {
                    continue;
                }
            }
            return true;
        }
        return false;
    });
}
#endif

LEDManager &LEDManager::instance() {
    static LEDManager instance;
    return instance;
}

void LEDManager::acknowledge_finished() {
    StatusLedsHandler::instance().acknowledge_finished();

#if HAS_SIDE_LEDS() && !HAS_DOOR_SENSOR()
    SideStripHandler::instance().idle_ping();
#endif
}

void LEDManager::init() {
    const uint32_t stored_screen_brightness = config_store().screen_brightness_by_state.get();
    const uint32_t valid_screen_brightness = sanitize_screen_brightness_by_state(stored_screen_brightness);
    if (stored_screen_brightness != valid_screen_brightness) {
        config_store().screen_brightness_by_state.set(valid_screen_brightness);
    }
    // update the LEDs in init to turn them off (in case they were set to a color before a reset)
    // except the LCD backlight, set that to the configured readable Active brightness
    apply_lcd_brightness(active_screen_brightness());
    startup_activity_started_ms = ticks_ms();
    startup_activity_active = true;
#if HAS_SIDE_LEDS()
    SideStripHandler::instance().startup_activity_ping();
#endif
#if HAS_LEDS()
    #if HAS_LIGHT_DIMMING()
    lcd_dimming_enabled_ = config_store().lcd_dimming_enabled.get();
    #endif
    get_status_leds().update();
#endif
#if HAS_I2C_EXPANDER() && BOARD_IS_XBUDDY()
    leds::external_light_bar::apply(false);
#endif
#if HAS_SIDE_LED_DRIVER()
    get_side_leds().update();
#endif
}

void LEDManager::update() {
    const uint32_t now = freertos::millis();
    if (!rate_limiter.check(now)) {
        return;
    }

    std::lock_guard lock(power_panic_mutex);
    if (power_panic) {
        return;
    }

#if HAS_SIDE_LEDS()
    const auto chamber_door_state = chamber_door_state_for_leds();
#endif

    auto &status_leds_handler = leds::StatusLedsHandler::instance();

#if HAS_SIDE_LEDS()
    auto &side_strip_handler = SideStripHandler::instance();
    side_strip_handler.set_door_open(chamber_door_state.open, chamber_door_state.raw_data);
    #if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
    acknowledge_aborted_after_door_cycle(chamber_door_state.open);
    #endif

    side_strip_handler.update();
    status_leds_handler.set_idle_light_state(side_strip_handler.current_light_state());
    if (side_strip_handler.post_print_status_dismissed()) {
        status_leds_handler.acknowledge_finished();
    }
#endif

    status_leds_handler.update();

#if HAS_LIGHT_DIMMING()
    buddy::LightDimmer::instance().update();
#endif

    auto data = status_leds_handler.led_data();

    auto &status_leds = get_status_leds();
    for (uint8_t i = 0; i < data.size(); ++i) {
#if PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL()
        status_leds.set(uint32_t { 0 }, i);
#else
        status_leds.set(data[i].data, i);
#endif
    }
    update_lcd_brightness();

#if XBUDDY_EXTENSION_VARIANT_IS_STANDARD()
    // Bed LEDs copy LCD status bar strip
    buddy::xbuddy_extension().set_bed_leds_color(data[1].data);
#elif XBUDDY_EXTENSION_VARIANT_IS_iX()
    // Colored leds show the status LEDs color, unanimated
    auto &design_strip_handler = AFSDesignStripHandler::instance();
    design_strip_handler.update();
    buddy::xbuddy_extension().set_rgbw_led(design_strip_handler.color().data);

    // The white led is always fully on
    buddy::xbuddy_extension().set_white_led(255);
#endif

#if HAS_AC_CONTROLLER()
    // If we are printing set status as progress, otherwise static color
    auto color = ColorRGBW(data[1].r, data[1].g, data[1].b, data[1].w);
    leds::AcControllerLedsHandler::update(color, marlin_vars().sd_percent_done);
#endif

    status_leds.update();

#if HAS_SIDE_LEDS()
    #if HAS_I2C_EXPANDER() && BOARD_IS_XBUDDY() && !XBUDDY_EXTENSION_VARIANT_IS_STANDARD()
    leds::external_light_bar::apply(leds::external_light_bar::target_on(side_strip_handler.chamber_light_on()));
    #endif

    #if HAS_SIDE_LED_DRIVER()
    auto color = side_strip_handler.color();
    auto &side_leds = get_side_leds();
        #if PRINTER_IS_PRUSA_XL()
    const uint8_t second_led_green = static_cast<CFanCtlEnclosure &>(Fans::enclosure()).output_pwm();

    // On XL, there are two neopixel drivers, the first one controls RGB of
    // the RGBW LED strip. The second one controls the white color of the
    // RGBW LED strip on its Green channel and the XL enclosure fan on its
    // Red channel.
    //
    // The channels on these strips are also apparently being GRB, not RGB,
    // as the Neopixel driver expects.
    side_leds.set(ColorRGBW(color.g, color.r, color.b).data, 0);
    side_leds.set(ColorRGBW(second_led_green, color.w, 0).data, 1);
        #else
    for (uint8_t i = 0; i < side_led_driver_count; ++i) {
        side_leds.set(color.data, i);
    }
        #endif

    side_leds.update();
    #endif // HAS_SIDE_LED_DRIVER
#endif // HAS_SIDE_LEDS

#if HAS_INDX()
    // Mirror the same rendered pixel that is sent to the center of the front bar.
    indx_head_leds::update(data[1]);
#endif
}

#if !HAS_SIDE_LEDS() && HAS_LIGHT_DIMMING()
static bool use_idle_lcd_profile() {
    return LEDManager::instance().get_lcd_dimming_enabled()
        && buddy::LightDimmer::instance().get_mode() != buddy::DimmingMode::never
        && buddy::ActivityTracker::instance().is_idle();
}
#endif

void LEDManager::update_lcd_brightness() {
    if (!TaskDeps::check(TaskDeps::Tasks::bootstrap_done)) {
        apply_lcd_brightness(active_screen_brightness());
        return;
    }

#if HAS_SIDE_LEDS()
    apply_lcd_brightness(SideStripHandler::instance().current_screen_brightness());
#else
    const marlin_server::State printer_state = marlin_vars().print_state;
    const bool print_active = printer_state == marlin_server::State::PrintInit
        || printer_state == marlin_server::State::SerialPrintInit
        || marlin_server::is_printing_state(printer_state)
        || marlin_server::is_extended_paused_state(printer_state)
        || marlin_server::serial_print_active();
    const bool guided_activity = guided_activity_active();
    const uint32_t now = ticks_ms();
    if (startup_activity_active
        && !startup_activity_within_window(startup_activity_started_ms, now, startup_activity_duration_ms)) {
        startup_activity_active = false;
    }
    leds::LightState state = print_active
        ? leds::LightState::printing
        : (startup_activity_active || guided_activity
    #if HAS_LIGHT_DIMMING()
                    || !use_idle_lcd_profile()
    #endif
                ? leds::LightState::active
                : printer_state == marlin_server::State::Idle || printer_state == marlin_server::State::Finished || printer_state == marlin_server::State::Aborted || printer_state == marlin_server::State::Exit
                    ? leds::LightState::idle
                    : leds::LightState::active);
    const bool terminal_print_state = printer_state == marlin_server::State::Finished || printer_state == marlin_server::State::Aborted || printer_state == marlin_server::State::Idle || printer_state == marlin_server::State::Exit;
    if (print_active && !print_override_session_active) {
        print_screen_brightness_overridden = false;
        lcd_brightness_wake_until_ms = 0;
        lcd_brightness_wake_from_print_override = false;
        print_override_session_active = true;
    } else if (!print_active && terminal_print_state && print_override_session_active) {
        print_screen_brightness_overridden = false;
        lcd_brightness_wake_until_ms = 0;
        lcd_brightness_wake_from_print_override = false;
        print_override_session_active = false;
    }
    bool screen_wake_active = false;
    if (lcd_brightness_wake_from_print_override && lcd_brightness_wake_until_ms
        && now - lcd_brightness_wake_until_ms < screen_brightness_wake_ms
        && print_active && print_screen_brightness_overridden && print_screen_brightness_override < 15) {
        state = leds::LightState::active;
        screen_wake_active = true;
    } else if (lcd_brightness_wake_until_ms) {
        if (now - lcd_brightness_wake_until_ms < screen_brightness_wake_ms) {
            state = leds::LightState::active;
            screen_wake_active = true;
        } else {
            lcd_brightness_wake_until_ms = 0;
            lcd_brightness_wake_from_print_override = false;
        }
    }
    const uint8_t brightness = screen_wake_active
        ? lcd_brightness_wake_percent
        : print_active && print_screen_brightness_overridden
        ? print_screen_brightness_override
        : (config_store().screen_brightness_by_state.get() >> leds::light_state_shift(state)) & 0xff;
    #if HAS_LIGHT_DIMMING()
    if (lcd_dimming_enabled_ && !screen_wake_active && print_active && !print_screen_brightness_overridden
        && buddy::LightDimmer::instance().get_mode() == buddy::DimmingMode::always) {
        const auto pwm = buddy::LightDimmer::instance().brightness(std::min<uint8_t>(brightness, 100) * 255 / 100, buddy::DimDuringAlerts::no);
        apply_lcd_brightness((pwm * 100 + 127) / 255);
        return;
    }
    #endif
    apply_lcd_brightness(screen_wake_active
            ? brightness
            : print_active && print_screen_brightness_overridden
            ? std::min<uint8_t>(brightness, 100)
            : leds::clamp_screen_brightness(state, brightness));
#endif
}

bool LEDManager::lcd_brightness_is_off() const {
    return lcd_brightness_off;
}

#if !HAS_SIDE_LEDS()
bool LEDManager::wake_lcd_from_dim_idle() {
    const marlin_server::State printer_state = marlin_vars().print_state;
    const bool print_active = printer_state == marlin_server::State::PrintInit
        || printer_state == marlin_server::State::SerialPrintInit
        || marlin_server::is_printing_state(printer_state)
        || marlin_server::is_extended_paused_state(printer_state)
        || marlin_server::serial_print_active();
    if ((lcd_brightness_wake_from_print_override && lcd_brightness_wake_until_ms
            && ticks_ms() - lcd_brightness_wake_until_ms < screen_brightness_wake_ms
            && print_active && print_screen_brightness_overridden && print_screen_brightness_override < 15)
        || (lcd_brightness_wake_until_ms && ticks_ms() - lcd_brightness_wake_until_ms < screen_brightness_wake_ms)) {
        return false;
    }

    const bool guided_activity = guided_activity_active();
    const leds::LightState state = print_active
        ? leds::LightState::printing
        : (guided_activity
    #if HAS_LIGHT_DIMMING()
                    || !use_idle_lcd_profile()
    #endif
                ? leds::LightState::active
                : printer_state == marlin_server::State::Idle || printer_state == marlin_server::State::Finished || printer_state == marlin_server::State::Aborted || printer_state == marlin_server::State::Exit
                    ? leds::LightState::idle
                    : leds::LightState::active);
    const uint8_t brightness = print_active && print_screen_brightness_overridden
        ? print_screen_brightness_override
        : (config_store().screen_brightness_by_state.get() >> leds::light_state_shift(state)) & 0xff;
    if ((state != leds::LightState::idle && state != leds::LightState::deep_idle && state != leds::LightState::printing) || brightness >= 15) {
        return false;
    }
    lcd_brightness_wake_from_print_override = state == leds::LightState::printing;
    lcd_brightness_wake_until_ms = ticks_ms();
    lcd_brightness_wake_percent = lcd_brightness_wake_from_print_override ? leds::minimum_screen_brightness(leds::LightState::active)
                                                                          : active_screen_brightness();
    apply_lcd_brightness(lcd_brightness_wake_percent);
    return true;
}
#endif

#if !HAS_SIDE_LEDS()
uint8_t LEDManager::get_print_screen_brightness() const {
    if (print_screen_brightness_overridden) {
        return print_screen_brightness_override;
    }
    return leds::clamp_screen_brightness(
        leds::LightState::printing,
        (config_store().screen_brightness_by_state.get() >> leds::light_state_shift(leds::LightState::printing)) & 0xff);
}

void LEDManager::set_print_screen_brightness(uint8_t brightness) {
    print_screen_brightness_override = std::min<uint8_t>(brightness, 100);
    print_screen_brightness_overridden = true;
    lcd_brightness_wake_until_ms = 0;
    lcd_brightness_wake_from_print_override = false;
    apply_lcd_brightness(print_screen_brightness_override);
}
#endif

void LEDManager::enter_power_panic() {
    {
        std::lock_guard lock(power_panic_mutex);
        power_panic = true;
    }

    // normally, GUI is accessing LCD & LEDs SPIs, but this is called from the
    // task handling power panic, and we need to turn the leds off quickly. So
    // we'll steal the display's SPI in a hacky way.

    // Temporary suspend display task, so that it doesn't interfere with turning off leds
    osThreadSuspend(displayTaskHandle);

    // Safe mode for display SPI is enabled (that disables DMA transfers and writes directly to SPI)
    display::enable_safe_mode();

    // Reinitialize SPI, so that we terminate any ongoing transfers to display or leds
#if BOARD_IS_XLBUDDY()
    hw_init_spi_side_leds();
#endif

    spi_init_lcd();
    auto &status_leds = get_status_leds();
    status_leds.set_all(0x0);
    status_leds.update();

#if HAS_SIDE_LED_DRIVER()
    auto &side_leds = get_side_leds();
    side_leds.set_all(0x0);
    side_leds.update();
#endif

    // reenable display task
    osThreadResume(displayTaskHandle);
}

uint8_t LEDManager::get_lcd_brightness() const {
    return active_screen_brightness();
}

void LEDManager::set_lcd_brightness(uint8_t value) {
    value = clamp_screen_brightness(LightState::active, value);
#if HAS_SIDE_LEDS()
    SideStripHandler::instance().set_screen_brightness(LightState::active, value);
#else
    constexpr unsigned shift = light_state_shift(LightState::active);
    config_store().screen_brightness_by_state.apply([value](uint32_t &stored) {
        stored = (stored & ~(0xffu << shift)) | (uint32_t(value) << shift);
    });
#endif
}

/// The eye sees roughly the square root of the backlight power, so the PWM has to fall
/// much faster than the brightness at the dark end of the range.
/// @param brightness perceived brightness, 0 = off, 255 = full
static uint8_t lcd_backlight_pwm(uint8_t brightness) {
    return static_cast<uint8_t>(std::lround(brightness * brightness / 255.f));
}

#if HAS_LIGHT_DIMMING()
bool LEDManager::get_lcd_dimming_enabled() const {
    return lcd_dimming_enabled_;
}

void LEDManager::set_lcd_dimming_enabled(bool value) {
    config_store().lcd_dimming_enabled.set(value);
    lcd_dimming_enabled_ = value;
}
#endif

bool LEDManager::is_lcd_off() const {
    return lcd_brightness_is_off();
}

void LEDManager::apply_lcd_brightness(uint8_t brightness) {
    if (brightness > 100) {
        brightness = 100;
    }
    lcd_brightness_off = brightness == 0;

    static bool lcd_output_enabled = true;
    // The LED task runs continuously, including throughout post-print filtering.
    // Reapplying LCD control commands (or clearing an already sleeping panel)
    // on every tick competes with GUI redraws on the shared display bus.
    static int last_lcd_brightness = -1;
    [[maybe_unused]] const bool lcd_brightness_changed = last_lcd_brightness != brightness;
    last_lcd_brightness = brightness;

#if HAS_ST7789_DISPLAY()
    if (!lcd_brightness_changed) {
        return;
    }
    if (brightness == 0) {
        st7789v_suppress_display_writes(false);
        st7789v_brightness_set(0);
        st7789v_clear(0x0000);
        st7789v_suppress_display_writes(true);
        st7789v_brightness_disable();
        if (lcd_output_enabled) {
            st7789v_cmd_dispoff();
            st7789v_cmd_slpin();
            lcd_output_enabled = false;
        }
    } else {
        st7789v_suppress_display_writes(false);
        if (!lcd_output_enabled) {
            st7789v_brightness_enable();
            st7789v_cmd_slpout();
            st7789v_delay_ms(120);
            st7789v_cmd_dispon();
            lcd_output_enabled = true;
        }
        st7789v_brightness_enable();
        st7789v_brightness_set((brightness * 255) / 100);
    }
#else
    // LCD backlight is connected to the green channel of the fourth LED (index 3) on the status strip
    auto &status_leds = get_status_leds();
    const uint8_t pwm = lcd_backlight_pwm((brightness * 255) / 100);
    #if HAS_ILI9488_DISPLAY()
    const bool controller_backlight = buddy::hw::Configuration::Instance().has_display_backlight_control();
    if (lcd_brightness_changed && brightness == 0) {
        ili9488_suppress_display_writes(false);
        ili9488_clear_full_black();
        ili9488_suppress_display_writes(true);
        if (lcd_output_enabled) {
            ili9488_brightness_set(0);
            ili9488_brightness_disable();
            ili9488_cmd_dispoff();
            ili9488_cmd_slpin();
            lcd_output_enabled = false;
        }
    } else if (lcd_brightness_changed) {
        ili9488_suppress_display_writes(false);
        if (!lcd_output_enabled) {
            ili9488_cmd_slpout();
            osDelay(120);
            ili9488_brightness_enable();
            ili9488_cmd_dispon();
            lcd_output_enabled = true;
        }
        ili9488_brightness_enable();
        ili9488_brightness_set(controller_backlight ? pwm : 255);
    }
    #else
    constexpr bool controller_backlight = false;
    #endif
    // LCD sleep/wake owns only the backlight channel, never the three status
    // pixels. Blanking the whole strip here couples LCD interaction to status
    // illumination and interrupts the print animation on sleep/wake.
    status_leds.set(ColorRGBW(0, controller_backlight ? 255 : pwm, 0).data, 3);
    status_leds.update();
#endif
}

} // namespace leds
