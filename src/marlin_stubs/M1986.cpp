#include <option/has_wastebin_counter.h>
#include <option/has_serial_print.h>
#include <rme_preflight.hpp>
#include <option/has_wastebin_fill_tracking.h>
#include <marlin_stubs/PrusaGcodeSuite.hpp>
#include <gcode/gcode_parser.hpp>
#include <odometer.hpp>
#if HAS_WASTEBIN_FILL_TRACKING()
    #include <feature/wastebin_watcher/wastebin_watcher.hpp>
#endif
#include <Marlin/src/core/serial.h>
#include <inc/MarlinConfig.h>

static_assert(HAS_WASTEBIN_COUNTER());

/** \addtogroup G-Codes
 * @{
 */

/**
 *### M1986: Empty the wastebin
 *
 * Without parameters, on INDX: parks the head clear of the cleaner, prompts the user to empty the
 * bin and resets the counter on confirm (behind the "Empty Nozzle Cleaner" menu action, lives in
 * WastebinWatcher).
 *
 * The `R` argument can be used on other printers with wastebin counter to reset it.
 *
 *#### Usage
 *
 *    M1986                 ; prompt to empty the bucket
 *    M1986 Q               ; report count, threshold and capacity
 *    M1986 S1200           ; signal/set the current pellet count
 *    M1986 P2500           ; set the automatic-pause threshold (0 = capacity)
 *    M1986 R               ; reset the pellet count without a prompt
 */
void PrusaGcodeSuite::M1986() {
    GCodeParser2 p;
    if (!p.parse_marlin_command()) {
        return;
    }
    const bool reset_count = p.option<bool>('R').value_or(false);
#if HAS_WASTEBIN_FILL_TRACKING()
    auto &watcher = WastebinWatcher::instance();
    const auto count = p.option<uint32_t>('S');
    const auto threshold = p.option<uint32_t>('P');
    if ((p.has_option('P') && !threshold) || (p.has_option('S') && !count)
        || threshold.value_or(0) > NOZZLE_CLEANER_WASTEBIN_CAPACITY_EXTENDED) {
        SERIAL_ERROR_MSG("Invalid M1986 count or threshold");
        return;
    }
    if (count) {
        watcher.set_fill_level(*count);
    }
    if (threshold) {
        watcher.set_pause_threshold(*threshold);
    }
    if (reset_count) {
        watcher.mark_emptied();
    }
    if (p.has_option('Q') || count || threshold || p.has_option('R')) {
        SERIAL_ECHOLNPAIR("PURGE_BUCKET pellets=", watcher.fill_level(),
            " threshold=", watcher.pause_threshold(), " capacity=", watcher.capacity());
        return;
    }
    #if HAS_SERIAL_PRINT()
    if (p.has_option('I')) {
        const auto id = p.option<uint32_t>('I');
        if (id && rme_preflight::begin_empty(*id)) {
            rme_preflight::empty_finished(*id, watcher.pause_to_empty(/*full=*/false));
        }
        return;
    }
    #endif
    watcher.pause_to_empty(/*full=*/false);
#else
    if (reset_count) {
        Odometer_s::instance().reset_wastebin_droppings();
    }
#endif
}

/** @}*/
