/**
 * Marlin 3D Printer Firmware
 * Copyright (c) 2019 MarlinFirmware [https://github.com/MarlinFirmware/Marlin]
 *
 * Based on Sprinter and grbl.
 * Copyright (c) 2011 Camiel Gubbels / Erik van der Zalm
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

/**
 * queue.cpp - The G-code command queue
 */

#include "queue.h"
#include <rme_tune_delta.hpp>
GCodeQueue queue;
static rme_tune::Delta tune_delta;

#include "gcode.h"

#include "../lcd/ultralcd.h"
#include "../module/planner.h"
#include "../module/temperature.h"
#include "../Marlin.h"
#include <cstring>
#include <iterator>
#include <option/has_serial_print.h>
#if HAS_SERIAL_PRINT()
    #include "serial_printing.hpp"
    #include <rme_preflight.hpp>
#endif
#include "marlin_server.hpp"
#include <common/marlin_server_types/fsm/filament_change_phases.hpp>
#include <gcode/inject_queue.hpp>
#include <feature/cork/tracker.hpp>
#include <serial_remote_control.hpp>
#include <config_store/store_instance.hpp>
#include <filament.hpp>
#include <filament_preset_snapshot.hpp>
#include <filament_manufacturer.hpp>
#include <rme_protocol_parser.hpp>
#include <rme_live_control.hpp>
#include <option/has_chamber_api.h>
#if HAS_LOADCELL()
  #include <feature/extrusion_calibration.hpp>
#endif
#include <rme_mesh_area.hpp>
#include <rme_active_tool.hpp>
#include <rme_spool_join.hpp>
#include <rme_indx_workflow.hpp>
#include <indx_dock_tolerance.hpp>
#include <printer_lock.hpp>
#include <odometer.hpp>
#include <print_utils.hpp>
#include <tool_index.hpp>
#include <heap.h>
#include <fanctl.hpp>
#include <adc.hpp>
#include <cmath>
#include <feature/chamber/chamber.hpp>
#if XL_ENCLOSURE_SUPPORT()
  #include <hw/xl/xl_enclosure.hpp>
#endif
#include <FreeRTOS.h>
#include <option/has_side_leds.h>
#if HAS_SIDE_LEDS()
  #include <leds/side_strip_handler.hpp>
#endif
#include <option/has_tool_mapping.h>
#if HAS_TOOL_MAPPING()
  #include "../module/prusa/tool_mapper.hpp"
  #include <rme_tool_review.hpp>
  #include <gcode/gcode_info.hpp>
  #include <common/marlin_server_types/fsm/print_preview_phases.hpp>
  extern void rme_report_tool_mapping();
#endif
#if __has_include(<option/has_indx.h>)
  #include <option/has_indx.h>
  #define RME_HAS_INDX() HAS_INDX()
#else
  #define RME_HAS_INDX() 0
#endif
#if RME_HAS_INDX()
  #include <feature/dock_cooldown/controller.hpp>
  #include <puppies/INDX.hpp>
  #include <common/marlin_server_types/fsm/nozzle_mismatch_phases.hpp>
  #include <feature/tool_offset_wizard/has_tool_offset_nozzle_cleaning_wizard.hpp>
#endif
#include <option/has_mmu2.h>
#include <option/has_toolchanger.h>
#if HAS_TOOLCHANGER() && !RME_HAS_INDX()
  #include <puppies/Dwarf.hpp>
#endif
#include <option/has_chamber_filtration_api.h>
#include <option/has_xbuddy_extension.h>
#include <feature/chamber/material_cooling_policy.hpp>
#include <option/has_side_leds.h>
#include <option/has_spool_join.h>
#if HAS_SPOOL_JOIN()
  #include "../module/prusa/spool_join.hpp"
#endif
#if __has_include(<option/has_wastebin_fill_tracking.h>)
  #include <option/has_wastebin_fill_tracking.h>
  #define RME_HAS_WASTEBIN_FILL_TRACKING() HAS_WASTEBIN_FILL_TRACKING()
  #if RME_HAS_WASTEBIN_FILL_TRACKING()
    #include <fsm/wastebin_emptying_phases.hpp>
    #include <feature/wastebin_watcher/wastebin_watcher.hpp>
  #endif
#else
  #define RME_HAS_WASTEBIN_FILL_TRACKING() 0
#endif
#include <algorithm>
#if HAS_CRASH_DETECTION() && HAS_SERIAL_PRINT()
  #include <serial_collision_recovery.hpp>
#endif
#include <cerrno>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string_view>

extern "C" bool buddy_sdcard_upload_active();
extern "C" void buddy_sdcard_upload_handle_line(const char *command);
extern "C" bool buddy_sdcard_upload_start_command(const char *command);
extern "C" void buddy_sdcard_upload_finish_command();
extern "C" bool buddy_rme_file_service(const char *command);
extern "C" bool buddy_rme_firmware_service(const char *command);
extern "C" bool buddy_rme_binary_upload_active();
extern "C" void buddy_rme_binary_upload_byte(uint8_t byte);
extern "C" void buddy_rme_firmware_service_tick();
#include <marlin_server.hpp>

/**
 * GCode line number handling. Hosts may opt to include line numbers when
 * sending commands to Marlin, and lines will be checked for sequentiality.
 * M110 N<int> sets the current line number.
 */
long gcode_N, GCodeQueue::last_N, GCodeQueue::stopped_N = 0;

/**
 * GCode Command Queue
 * A simple ring buffer of BUFSIZE command strings.
 *
 * Commands are copied into this buffer by the command injectors
 * (immediate, serial, sd card) and they are processed sequentially by
 * the main loop. The gcode.process_next_command method parses the next
 * command and hands off execution to individual handler functions.
 */
uint8_t GCodeQueue::length = 0,  // Count of commands in the queue
        GCodeQueue::index_r = 0, // Ring buffer read position
        GCodeQueue::index_w = 0; // Ring buffer write position

char GCodeQueue::command_buffer[GCodeQueue::recovery_capacity][MAX_CMD_SIZE];

uint32_t GCodeQueue::sdpos = GCodeQueue::SDPOS_INVALID;
uint32_t GCodeQueue::last_executed_sdpos = GCodeQueue::SDPOS_INVALID;
uint32_t GCodeQueue::executed_commmand_count = 0;
uint32_t GCodeQueue::sdpos_buffer[GCodeQueue::recovery_capacity];
bool GCodeQueue::current_command_serial = false;
bool GCodeQueue::pause_serial_commands = false;

/*
 * The port that the command was received on
 */
#if NUM_SERIAL > 1
  // #error dead code found by automatic analyses (see BFW-5461)
  int16_t GCodeQueue::port[GCodeQueue::recovery_capacity];
#endif

/**
 * Serial command injection
 */

// Number of characters read in the current line of serial input
static int serial_count[NUM_SERIAL] = { 0 };

bool send_ok[GCodeQueue::recovery_capacity];

/**
 * Next Injected Command pointer. nullptr if no commands are being injected.
 * Used by Marlin internally to ensure that commands initiated from within
 * are enqueued ahead of any pending serial or sd card commands.
 */
static PGM_P injected_commands_P = nullptr;

GCodeQueue::GCodeQueue() {
  // Send "ok" after commands by default
  for (uint8_t i = 0; i < COUNT(send_ok); i++) send_ok[i] = true;
}

/**
 * Check whether there are any commands yet to be executed
 */
bool GCodeQueue::has_commands_queued() {
  // Held job moves are pending, not pause housekeeping. Internal injected
  // recovery commands must still count as busy and execute before parking.
  return (queue.length
    #if HAS_SERIAL_PRINT()
      && !marlin_server::serial_print_fifo_held()
    #endif
  ) || (injected_commands_P
    #if HAS_CRASH_DETECTION() && HAS_SERIAL_PRINT()
      && !buddy::serial_collision::pending()
    #endif
  );
}

bool GCodeQueue::current_command_from_serial() {
  return current_command_serial;
}

/**
 * Clear the Marlin command queue
 */
void GCodeQueue::clear() {
  sdpos = last_executed_sdpos;
  index_r = index_w = length = 0;
  buddy::cork::tracker.clear();
}

/**
 * Once a new command is in the ring buffer, call this to commit it
 */
void GCodeQueue::_commit_command(bool say_ok
  #if NUM_SERIAL > 1
    // #error dead code found by automatic analyses (see BFW-5461)
    , int16_t p/*=-1*/
  #endif
) {
  send_ok[index_w] = say_ok;
  #if NUM_SERIAL > 1
    // #error dead code found by automatic analyses (see BFW-5461)
    port[index_w] = p;
  #endif
  sdpos_buffer[index_w] = sdpos;

  if (++index_w >= recovery_capacity) index_w = 0;
  length++;
}

/**
 * Copy a command from RAM into the main command buffer.
 * Return true if the command was successfully added.
 * Return false for a full buffer, a comment, or a command that would not
 * fit a queue slot (>= MAX_CMD_SIZE).
 */
bool GCodeQueue::_enqueue(const char* cmd, bool say_ok/*=false*/
  #if NUM_SERIAL > 1
    // #error dead code found by automatic analyses (see BFW-5461)
    , int16_t pn/*=-1*/
  #endif
) {
  if (*cmd == ';' || length >= recovery_capacity) return false;
  char(&slot)[MAX_CMD_SIZE] = command_buffer[index_w];
  if (strlcpy(slot, cmd, std::size(slot)) >= std::size(slot)) return false;
  _commit_command(say_ok
    #if NUM_SERIAL > 1
      // #error dead code found by automatic analyses (see BFW-5461)
      , pn
    #endif
  );
  return true;
}

/**
 * Enqueue with Serial Echo
 * Return true if the command was consumed
 */
 [[nodiscard]] bool GCodeQueue::enqueue_one(const char* cmd, bool echo/*=true*/) {

  //SERIAL_ECHOPGM("enqueue_one(\"");
  //SERIAL_ECHO(cmd);
  //SERIAL_ECHOPGM("\") \n");

  if (*cmd == 0 || *cmd == '\n' || *cmd == '\r' || *cmd == ';') return true;

  if (_enqueue(cmd)) {
    if (echo) {
        SERIAL_ECHO_START();
        SERIAL_ECHOLNPAIR(MSG_ENQUEUEING, cmd, "\"");
    }
    return true;
  }
  return false;
}

/**
 * Process the next "immediate" command.
 * Return 'true' if any commands were processed,
 * or remain to process.
 */
bool GCodeQueue::process_injected_command() {
  #if HAS_CRASH_DETECTION() && HAS_SERIAL_PRINT()
    // A pre-existing pause/runout/UI macro must not alter checkpoint state
    // while waiting for consent, homing or restoring the interrupted move.
    // Serial ISR recovery uses direct handlers, not this injection stream.
    if (buddy::serial_collision::pending()) return false;
  #endif
  if (injected_commands_P == nullptr) {
    const auto inject_gcode = inject_queue.get_gcode();
    if (inject_gcode.has_value()) {
      // successfully received G-Code stream [const char *]
      injected_commands_P = *inject_gcode;
    } else if (inject_gcode.error() == InjectQueue::GetGCodeError::empty) {
      // Empty inject_queue -> continue parsing standard G-Code queue
      return false;
    } else {
      // Inject G-Code is not ready yet (buffering from file)
      // or loading error occurred, in both cases skip standard G-Code queue
      return true;
    }
  }

  char c;
  size_t i = 0;
  while ((c = pgm_read_byte(&injected_commands_P[i])) && c != '\n') i++;

  // Extract current command and move pointer to next command
  char cmd[i + 1];
  memcpy_P(cmd, injected_commands_P, i);
  cmd[i] = '\0';
  #if HAS_CRASH_DETECTION() && HAS_SERIAL_PRINT()
    // Internal macros may change modes/tools too. Drain protected print moves
    // before consuming the macro pointer, but not during recovery housekeeping.
    if (i && !buddy::serial_collision::prepare("")) return true;
  #endif
  injected_commands_P = c ? injected_commands_P + i + 1 : nullptr;

  // Execute command if non-blank
  if (i) {
    parser.parse(cmd);
    PORT_REDIRECT(SERIAL_PORT);
    gcode.process_parsed_command();
  }
  return true;
}

/**
 * Enqueue one or many commands to inject_queue, to run from program memory.
 * Do not inject a comment or use leading spaces!
 * G-Codes are enqueued only if inject_queue is not already full
 * Note: process_injected_command() will be called to drain any commands afterwards
 */
void GCodeQueue::inject_P(ConstexprString pgcode) { inject(GCodeLiteral(pgcode)); }

/**
 * Enqueue action to inject_queue, if inject_queue isn't already full
 */
bool GCodeQueue::inject(InjectQueueRecord request) { 
  return inject_queue.try_push(request);
}

/**
 * Enqueue and return only when commands are actually enqueued.
 * Never call this from a G-code handler!
 */
void GCodeQueue::enqueue_one_now(const char* cmd) { while (!enqueue_one(cmd)) idle(true); }

/**
 * Enqueue from program memory and return only when commands are actually enqueued
 * Never call this from a G-code handler!
 */
void GCodeQueue::enqueue_now_P(PGM_P const pgcode) {
  size_t i = 0;
  PGM_P p = pgcode;
  for (;;) {
    char c;
    while ((c = pgm_read_byte(&p[i])) && c != '\n') i++;
    char cmd[i + 1];
    memcpy_P(cmd, p, i);
    cmd[i] = '\0';
    enqueue_one_now(cmd);
    if (!c) break;
    p += i + 1;
  }
}

/**
 * Send an "ok" message to the host, indicating
 * that a command was successfully processed.
 *
 * If ADVANCED_OK is enabled also include:
 *   N<int>  Line number of the command, if any
 *   P<int>  Planner space remaining
 *   B<int>  Block queue space remaining
 */
void GCodeQueue::ok_to_send() {
  #if NUM_SERIAL > 1
    // #error dead code found by automatic analyses (see BFW-5461)
    const int16_t pn = port[index_r];
    if (pn < 0) return;
    PORT_REDIRECT(pn);
  #endif
  if (!send_ok[index_r]) return;
  SERIAL_ECHOPGM(MSG_OK);
  #if ENABLED(ADVANCED_OK)
    // #error dead code found by automatic analyses (see BFW-5461)
    char* p = command_buffer[index_r];
    if (*p == 'N') {
      SERIAL_ECHO(' ');
      SERIAL_ECHO(*p++);
      while (NUMERIC_SIGNED(*p))
        SERIAL_ECHO(*p++);
    }
    SERIAL_ECHOPGM(" P"); SERIAL_ECHO(int(BLOCK_BUFFER_SIZE - planner.movesplanned() - 1));
    // Recovery reserve slots are intentionally hidden from normal host flow
    // control. Never advertise them as additional streaming capacity.
    SERIAL_ECHOPGM(" B"); SERIAL_ECHO(length < BUFSIZE ? BUFSIZE - length : 0);
  #endif
  SERIAL_EOL();
}

/**
 * Send a "Resend: nnn" message to the host to
 * indicate that a command needs to be re-sent.
 */
void GCodeQueue::flush_and_request_resend() {
  #if NUM_SERIAL > 1
    // #error dead code found by automatic analyses (see BFW-5461)
    const int16_t p = port[index_r];
    if (p < 0) return;
    PORT_REDIRECT(p);
  #endif
  SERIAL_FLUSH();
  SERIAL_ECHOPGM(MSG_RESEND);
  SERIAL_ECHOLN(last_N + 1);
  ok_to_send();
}

inline bool serial_data_available() {
  return false
    || MYSERIAL0.available()
    #if NUM_SERIAL > 1
      // #error dead code found by automatic analyses (see BFW-5461)
      || MYSERIAL1.available()
    #endif
  ;
}

inline int read_serial(const uint8_t index) {
  switch (index) {
    case 0: return MYSERIAL0.read();
    #if NUM_SERIAL > 1
      // #error dead code found by automatic analyses (see BFW-5461)
      case 1: return MYSERIAL1.read();
    #endif
    default: return -1;
  }
}

void GCodeQueue::gcode_line_error(PGM_P const err, const int8_t port) {
  PORT_REDIRECT(port);
  SERIAL_ERROR_START();
  serialprintPGM(err);
  SERIAL_ECHOLN(last_N);
  while (read_serial(port) != -1);           // clear out the RX buffer
  flush_and_request_resend();
  serial_count[port] = 0;
}

FORCE_INLINE bool is_M29(const char * const cmd) {  // matches "M29" & "M29 ", but not "M290", etc
  const char * const m29 = strstr_P(cmd, PSTR("M29"));
  return m29 && !NUMERIC(m29[3]);
}

static bool command_code_is(const char *cmd, const char letter, const long code) {
  while (*cmd == ' ') cmd++;
  if (*cmd == 'N') {
    cmd++;
    while (*cmd == '-' || NUMERIC(*cmd)) cmd++;
    while (*cmd == ' ') cmd++;
  }

  if (*cmd != letter) return false;

  char *end = nullptr;
  const long parsed = strtol(cmd + 1, &end, 10);
  return end != cmd + 1 && parsed == code && (*end == '\0' || *end == ' ' || *end == '*');
}

static std::optional<long> numbered_command_line(const char *cmd) {
  while (*cmd == ' ') cmd++;
  if (*cmd++ != 'N') return std::nullopt;
  char *end = nullptr;
  const long line = strtol(cmd, &end, 10);
  return end != cmd ? std::optional<long> { line } : std::nullopt;
}

static bool is_print_abort_command(const char *cmd) {
  return command_code_is(cmd, 'M', 604) || command_code_is(cmd, 'M', 524);
}

static bool is_priority_service_command(const char *command) {
  if (command_code_is(command, 'M', 108)
      || command_code_is(command, 'M', 112)
      || command_code_is(command, 'M', 410)
      || command_code_is(command, 'M', 601)
      || command_code_is(command, 'M', 602)
      || is_print_abort_command(command)) {
    return true;
  }
  if (command_code_is(command, 'M', 876)) {
    return strchr(command, 'Q') || strchr(command, 'S') || strchr(command, 'A');
  }
  if (command_code_is(command, 'M', 1601)) {
    return strchr(command, 'C') || strchr(command, 'U') || strchr(command, 'A');
  }
  return false;
}

static bool response_name_equal(const std::string_view requested, const char *canonical) {
  const std::string_view expected { canonical };
  return requested.size() == expected.size()
    && std::equal(requested.begin(), requested.end(), expected.begin(), [](const char lhs, const char rhs) {
         return std::tolower(static_cast<unsigned char>(lhs)) == std::tolower(static_cast<unsigned char>(rhs));
       });
}

static std::optional<std::string_view> command_string_parameter(const char *command, const char parameter) {
  const char *value = strchr(command, parameter);
  if (!value) {
    return std::nullopt;
  }
  value++;
  while (*value == ' ') value++;
  const bool quoted = *value == '"';
  if (quoted) value++;
  const char *end = value;
  while (*end && *end != '*' && (quoted ? *end != '"' : *end != ' ')) end++;
  if (end == value || (quoted && *end != '"')) {
    return std::nullopt;
  }
  return std::string_view { value, static_cast<size_t>(end - value) };
}

static bool dialog_blocks_generic_resume() {
  return marlin_vars().peek_fsm_states([](const fsm::States &states) {
    const auto top = states.get_top();
    if (!top) {
      return false;
    }
    if (top->fsm_type == ClientFSM::Printing
        #if HAS_SERIAL_PRINT()
          || top->fsm_type == ClientFSM::Serial_printing
        #endif
    ) {
      return false;
    }
    const auto &responses = ClientResponses::get_fsm_responses(top->fsm_type, top->data.GetPhase());
    return std::any_of(responses.begin(), responses.end(), [](const Response response) {
      return response != Response::_none;
    });
  });
}

static const char *command_payload(const char *command) {
  while (*command == ' ') command++;
  if (*command == 'N') {
    command++;
    while (*command == '-' || NUMERIC(*command)) command++;
    while (*command == ' ') command++;
  }
  return command;
}

static bool handle_remote_ui_service(const char *command) {
  command = command_payload(command);
  constexpr char prefix[] = "@RME UI ";
  if (strncmp(command, prefix, sizeof(prefix) - 1) != 0) {
    return false;
  }
  command += sizeof(prefix) - 1;

  if (strncmp(command, "ENABLE ", 7) == 0) {
    const char *enable = command + 7;
    char *end = nullptr;
    const long value = strtol(enable, &end, 10);
    if (end != enable && (value == 0 || value == 1)) {
      serial_remote_control::set_enabled(value == 1);
    }
    return true;
  }

  serial_remote_control::Action action;
  int16_t value = 0;
  if (strncmp(command, "ENCODER ", 8) == 0) {
    const char *jog = command + 8;
    char *end = nullptr;
    const long parsed = strtol(jog, &end, 10);
    if (end == jog || parsed < -100 || parsed > 100 || parsed == 0) {
      return true;
    }
    action = serial_remote_control::Action::encoder;
    value = static_cast<int16_t>(parsed);
  } else if (strncmp(command, "CLICK", 5) == 0) {
    action = serial_remote_control::Action::click;
  } else if (strncmp(command, "BACK", 4) == 0) {
    action = serial_remote_control::Action::back;
  } else if (strncmp(command, "HOME", 4) == 0) {
    action = serial_remote_control::Action::home;
  } else {
    return false;
  }

  serial_remote_control::enqueue(action, value);
  return true;
}

static std::optional<std::string_view> remote_value(const std::string_view command, const std::string_view key) {
  return rme_protocol::value(command, key);
}

static std::optional<long> remote_number(const std::string_view command, const std::string_view key, const int base = 10) {
  return rme_protocol::signed_number(command, key, base);
}

static std::optional<float> remote_decimal(const std::string_view command, const std::string_view key) {
  return rme_protocol::decimal_number(command, key);
}

static std::optional<uint32_t> remote_transaction(const std::string_view command) {
  return rme_protocol::transaction(command);
}

static void report_remote_lock() {
  SERIAL_ECHOPGM("RME_LOCK enabled=");
  SERIAL_ECHO(printer_lock::enabled() ? 1 : 0);
  SERIAL_ECHOPGM(" locked=");
  SERIAL_ECHOLN(printer_lock::locked() ? 1 : 0);
}

static bool handle_remote_lock_service(const std::string_view command) {
  constexpr std::string_view prefix = "@RME LOCK ";
  if (!command.starts_with(prefix)) return false;
  const auto action = command.substr(prefix.size());
  if (action.starts_with("QUERY")) {
    report_remote_lock();
  } else if (action.starts_with("NOW")) {
    printer_lock::lock();
    serial_remote_control::set_enabled(false);
    SerialPrinting::notify_configuration("lock", "state", true, remote_transaction(command).value_or(0));
  } else if (action.starts_with("UNLOCK")) {
    const auto pin = remote_number(command, "pin");
    const auto digits = remote_number(command, "digits");
    if (pin && digits && *digits >= 4 && *digits <= 9 && printer_lock::check_pin(*pin, *digits)) {
      printer_lock::unlock();
      SerialPrinting::notify_configuration("lock", "state", true, remote_transaction(command).value_or(0));
    }
  } else if (action.starts_with("SET")) {
    if (printer_lock::locked()) {
      return true;
    }
    const auto pin = remote_number(command, "pin");
    const auto digits = remote_number(command, "digits");
    if (pin || digits) {
      if (!pin || !digits || *digits < 4 || *digits > 9) {
        return true;
      }
      config_store().printer_lock_pin.set(*pin);
      config_store().printer_lock_pin_length.set(*digits);
    }
    if (const auto timeout = remote_number(command, "timeout"); timeout && *timeout >= 0 && *timeout <= 65535)
      config_store().printer_lock_timeout_s.set(*timeout);
    if (const auto serial = remote_number(command, "serial"); serial && (*serial == 0 || *serial == 1))
      config_store().printer_lock_accept_serial.set(*serial);
    if (const auto enabled = remote_number(command, "enabled"); enabled && (*enabled == 0 || *enabled == 1)) {
      if (!*enabled || config_store().printer_lock_pin_length.get() >= 4)
        config_store().printer_lock_enabled.set(*enabled);
    }
    SerialPrinting::notify_configuration("lock", "settings", true, remote_transaction(command).value_or(0));
  } else return false;
  return true;
}

static void report_remote_theme() {
  SERIAL_ECHOPGM("RME_THEME primary="); SERIAL_ECHO(config_store().ui_theme_primary_color.get());
  SERIAL_ECHOPGM(" progress="); SERIAL_ECHO(config_store().ui_theme_progress_color.get());
  SERIAL_ECHOPGM(" warning="); SERIAL_ECHO(config_store().ui_theme_warning_color.get());
  SERIAL_ECHOPGM(" error="); SERIAL_ECHO(config_store().ui_theme_error_color.get());
  SERIAL_ECHOPGM(" image="); SERIAL_ECHOLN(config_store().ui_theme_image_color.get());
}

template <typename StoreItem>
static void set_remote_color(const std::string_view command, const std::string_view key, StoreItem &item) {
  if (const auto value = remote_number(command, key, 16); value && *value >= 0 && *value <= 0xffffff)
    item.set(*value);
}

static bool handle_remote_theme_service(const std::string_view command) {
  constexpr std::string_view prefix = "@RME THEME ";
  if (!command.starts_with(prefix)) return false;
  const auto action = command.substr(prefix.size());
  if (action.starts_with("QUERY")) {
    report_remote_theme();
  } else if (action.starts_with("SET")) {
    if (printer_lock::locked()) {
      return true;
    }
    set_remote_color(command, "primary", config_store().ui_theme_primary_color);
    set_remote_color(command, "progress", config_store().ui_theme_progress_color);
    set_remote_color(command, "warning", config_store().ui_theme_warning_color);
    set_remote_color(command, "error", config_store().ui_theme_error_color);
    set_remote_color(command, "image", config_store().ui_theme_image_color);
    serial_remote_control::reload_theme();
    SerialPrinting::notify_configuration("theme", "colors", true, remote_transaction(command).value_or(0));
  } else return false;
  return true;
}

static bool handle_remote_light_service(const std::string_view command) {
  constexpr std::string_view prefix = "@RME LIGHT ";
  if (!command.starts_with(prefix)) return false;
  const auto action = command.substr(prefix.size());
  if (action.starts_with("QUERY")) {
    constexpr const char *state_names[] = { "deep_idle", "idle", "active", "printing" };
    SERIAL_ECHOPGM("RME_LIGHT screen_persistent=");
    const auto lights = serial_remote_control::light_status();
    SERIAL_ECHO((lights.screen_by_state >> 24) & 0xff);
    SERIAL_ECHOPGM(" chamber_print=");
    SERIAL_ECHO(lights.print_chamber);
    SERIAL_ECHOPGM(" screen_print=");
    SERIAL_ECHO(lights.print_screen);
    SERIAL_ECHOPGM(" status_print=");
    SERIAL_ECHO(lights.print_status);
    SERIAL_ECHOPGM(" schema=2 screen_supported=1 chamber_supported=");
    SERIAL_ECHO(lights.chamber_supported ? 1 : 0);
    SERIAL_ECHOPGM(" status_supported=");
    SERIAL_ECHO(lights.status_supported ? 1 : 0);
    SERIAL_ECHOPGM(" screen="); SERIAL_ECHO(lights.screen_by_state);
    SERIAL_ECHOPGM(" chamber="); SERIAL_ECHO(lights.chamber_by_state);
    SERIAL_ECHOPGM(" status="); SERIAL_ECHO(lights.status_by_state);
    SERIAL_EOL();
    for (uint8_t i = 0; i < 4; ++i) {
      const uint8_t shift = i * 8;
      SERIAL_ECHOPGM("RME_LIGHT_STATE state="); SERIAL_ECHO(state_names[i]);
      SERIAL_ECHOPGM(" screen="); SERIAL_ECHO((lights.screen_by_state >> shift) & 0xff);
      SERIAL_ECHOPGM(" chamber="); SERIAL_ECHO((lights.chamber_by_state >> shift) & 0xff);
      SERIAL_ECHOPGM(" status="); SERIAL_ECHO((lights.status_by_state >> shift) & 0xff);
      SERIAL_EOL();
    }
    SERIAL_ECHOPGM("RME_LIGHT_POLICY activity_timeout_s="); SERIAL_ECHO(lights.activity_timeout_s);
    SERIAL_ECHOPGM(" event_timeout_s="); SERIAL_ECHO(lights.event_timeout_s);
    SERIAL_ECHOPGM(" off_timeout_s="); SERIAL_ECHO(lights.off_timeout_s);
    SERIAL_ECHOPGM(" door_holds_active="); SERIAL_ECHO(lights.door_holds_active ? 1 : 0);
    SERIAL_ECHOPGM(" post_print_hold="); SERIAL_ECHO(lights.post_print_hold_enabled ? 1 : 0);
    SERIAL_ECHOPGM(" status_finished_hold_s="); SERIAL_ECHO(lights.status_finished_hold_s);
    SERIAL_EOL();
    SERIAL_ECHOPGM("RME_LIGHT_LIVE state=");
    SERIAL_ECHO(lights.current_state >= 0 && lights.current_state < 4 ? state_names[lights.current_state] : "unknown");
    SERIAL_ECHOPGM(" screen="); SERIAL_ECHO(lights.current_screen);
    SERIAL_ECHOPGM(" chamber="); SERIAL_ECHO(lights.current_chamber);
    SERIAL_ECHOPGM(" print_screen="); SERIAL_ECHO(lights.print_screen);
    SERIAL_ECHOPGM(" print_chamber="); SERIAL_ECHO(lights.print_chamber);
    SERIAL_ECHOPGM(" print_status="); SERIAL_ECHO(lights.print_status);
#if HAS_SIDE_LEDS()
    SERIAL_ECHOPGM(" hold="); SERIAL_ECHO(lights.active_hold ? 1 : 0);
#endif
    SERIAL_EOL();
  } else if (rme_protocol::action_is(action, "MODE")) {
#if HAS_SIDE_LEDS()
    const auto mode = remote_number(command, "value");
    if (!printer_lock::locked() && mode && *mode >= 0 && *mode <= 2) {
      leds::SideStripHandler::instance().set_chamber_mode(*mode);
    } else {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=light code=invalid_or_locked");
    }
#else
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=light code=unsupported");
#endif
  } else if (rme_protocol::action_is(action, "LCD")) {
#if HAS_SIDE_LEDS()
    const auto on = remote_number(command, "value");
    if (!printer_lock::locked() && on && (*on == 0 || *on == 1)) {
      leds::SideStripHandler::instance().set_screen_on(*on != 0);
    } else {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=light code=invalid_or_locked");
    }
#else
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=light code=unsupported");
#endif
  } else if (action.starts_with("HOLD")) {
#if HAS_SIDE_LEDS()
    if (!serial_remote_control::session_active()) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=light code=session_required");
      return true;
    }
    const auto active = remote_number(command, "active");
    if (!active || (*active != 0 && *active != 1)) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=light code=invalid_argument field=active");
      return true;
    }
    const auto result = serial_remote_control::set_light_hold(*active == 1);
    if (result == serial_remote_control::LightHoldResult::unsupported) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=light code=unsupported feature=light_hold");
    } else if (result == serial_remote_control::LightHoldResult::printer_busy) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=light code=printer_busy");
    } else if (result == serial_remote_control::LightHoldResult::changed) {
      SerialPrinting::notify_configuration("light", "hold", true, remote_transaction(command).value_or(0));
    }
#else
    SERIAL_ECHOLNPGM("echo:RME_ERROR code=unsupported feature=hold");
#endif
  } else if (action.starts_with("TEMP")) {
    const auto screen = remote_number(command, "screen").value_or(-1);
    const auto chamber = remote_number(command, "chamber").value_or(-1);
    const auto status = remote_number(command, "status").value_or(-1);
    serial_remote_control::set_temporary_lights(screen, chamber, status);
    SerialPrinting::notify_configuration("light", "temporary", true, remote_transaction(command).value_or(0));
  } else if (action.starts_with("SET")) {
    if (printer_lock::locked()) {
      return true;
    }
    const auto screen = remote_number(command, "screen", 16);
    const auto chamber = remote_number(command, "chamber", 16);
    const auto status = remote_number(command, "status", 16);
    if (screen && chamber && status)
      serial_remote_control::set_persistent_lights(*screen, *chamber, *status);
    SerialPrinting::notify_configuration("light", "persistent", true, remote_transaction(command).value_or(0));
  } else return false;
  return true;
}

static void report_remote_filaments() {
  constexpr size_t total = preset_filament_type_count + user_filament_type_count;
  for (size_t i = 0; i < total; ++i) {
    const bool user = i >= preset_filament_type_count;
    // Preset IDs are sparse (10/11 are absent without an HT hotend).
    // Query real IDs, not display-order indexes: an enum hole cannot safely
    // index the compact parameter table. Keep user profile IDs unchanged.
    const size_t slot = user ? i - preset_filament_type_count : std::to_underlying(preset_filament_types[i]);
    const FilamentType type = user
      ? FilamentType { UserFilamentType { static_cast<uint8_t>(slot) } }
      : FilamentType { static_cast<PresetFilamentType>(slot) };
    const auto params = type.parameters();
    SERIAL_ECHO("RME_FILAMENT user="); SERIAL_ECHO(user ? 1 : 0);
    SERIAL_ECHO(" slot="); SERIAL_ECHO(slot);
    SERIAL_ECHO(" name="); SERIAL_ECHO(params.name.data());
    SERIAL_ECHO(" nozzle="); SERIAL_ECHO(params.nozzle_temperature);
    SERIAL_ECHO(" preheat="); SERIAL_ECHO(params.nozzle_preheat_temperature);
    SERIAL_ECHO(" bed="); SERIAL_ECHO(params.heatbed_temperature);
#if HAS_FILAMENT_MATERIAL_FAMILY_PARAM()
    SERIAL_ECHO(" base=");
    if (params.base_preset) SERIAL_ECHO(FilamentType { *params.base_preset }.parameters().name.data());
    else SERIAL_ECHO("none");
#endif
#if HAS_FILAMENT_HEATBREAK_PARAM()
    SERIAL_ECHO(" heatbreak="); SERIAL_ECHO(params.heatbreak_temperature);
#endif
#if HAS_CHAMBER_API()
    SERIAL_ECHO(" chamber_min="); SERIAL_ECHO(params.chamber_min_temperature.value_or(-1));
    SERIAL_ECHO(" chamber_max="); SERIAL_ECHO(params.chamber_max_temperature.value_or(-1));
    SERIAL_ECHO(" chamber_target="); SERIAL_ECHO(params.chamber_target_temperature.value_or(-1));
    SERIAL_ECHO(" filtration="); SERIAL_ECHO(params.requires_filtration ? 1 : 0);
#endif
    SERIAL_ECHO(" abrasive="); SERIAL_ECHO(params.is_abrasive ? 1 : 0);
    SERIAL_ECHO(" flexible="); SERIAL_ECHOLN(params.is_flexible ? 1 : 0);
  }
}

static bool handle_remote_filament_service(const std::string_view command) {
  constexpr std::string_view prefix = "@RME FILAMENT ";
  if (!command.starts_with(prefix)) return false;
  const auto action = command.substr(prefix.size());
  if (action.starts_with("QUERY")) {
    report_remote_filaments();
  } else if (action.starts_with("ASSIGN")) {
    if (printer_lock::locked()) return true;
    const auto tool = remote_number(command, "tool");
    if (!tool || *tool < 0 || static_cast<size_t>(*tool) >= VirtualToolIndex::count) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR code=invalid_filament_tool");
      return true;
    }

    FilamentType type = config_store().get_filament_type(VirtualToolIndex::from_raw(static_cast<uint8_t>(*tool)));
    if (const auto expected = remote_value(command, "if_profile")) {
      // Metadata repair is conditional on the exact profile observed by the
      // host. Never relabel a newly selected spool or an active print.
      if (!marlin_server::printer_idle() || marlin_server::printer_paused_extended() || marlin_server::serial_print_active()
          || type.parameters().name != *expected || remote_value(command, "profile")) {
        SERIAL_ECHOLNPGM("echo:RME_ERROR code=stale_filament_material_repair");
        return true;
      }
    }
    if (const auto profile = remote_value(command, "profile")) {
      type = FilamentType::from_name(*profile);
      if (type == FilamentType::none) {
        SERIAL_ECHOLNPGM("echo:RME_ERROR code=invalid_filament_profile");
        return true;
      }
    }

    if (const auto material = remote_value(command, "material")) {
#if HAS_FILAMENT_MATERIAL_FAMILY_PARAM()
      auto params = type.parameters();
      if (*material == "none") {
        if (!type.is_customizable()) {
          SERIAL_ECHOLNPGM("echo:RME_ERROR code=immutable_filament_material");
          return true;
        }
        params.base_preset = std::nullopt;
      } else {
        const auto material_type = FilamentType::from_name(*material);
        const auto preset = std::get_if<PresetFilamentType>(&material_type);
        if (!preset) {
          SERIAL_ECHOLNPGM("echo:RME_ERROR code=invalid_filament_material");
          return true;
        }
        if (type.is_customizable()) {
          params.base_preset = *preset;
        } else if (type != material_type) {
          SERIAL_ECHOLNPGM("echo:RME_ERROR code=filament_material_mismatch");
          return true;
        }
      }
      if (type.is_customizable()) type.set_parameters(params);
#else
      SERIAL_ECHOLNPGM("echo:RME_ERROR code=unsupported_filament_material");
      return true;
#endif
    }

    config_store().set_filament_type(VirtualToolIndex::from_raw(static_cast<uint8_t>(*tool)), type);
    const auto assigned = type.parameters();
    SERIAL_ECHO("RME_FILAMENT_ASSIGNED tool="); SERIAL_ECHO(*tool);
    SERIAL_ECHO(" material="); SERIAL_ECHO(filament_material_name(assigned).data());
    SERIAL_ECHO(" profile="); SERIAL_ECHOLN(assigned.name.data());
    SerialPrinting::notify_configuration("filament", "loaded", true, remote_transaction(command).value_or(0));
  } else if (action.starts_with("SET") || action.starts_with("CREATE")) {
    if (printer_lock::locked()) {
      return true;
    }
    const auto slot = remote_number(command, "slot");
    if (!slot || *slot < 0 || static_cast<size_t>(*slot) >= user_filament_type_count) {
      return true;
    }
    const FilamentType type = UserFilamentType { static_cast<uint8_t>(*slot) };
    const auto previous_params = type.parameters();
    const bool previous_visible = type.is_visible();
    auto params = previous_params;
    if (const auto name = remote_value(command, "name"); name && name->size() < filament_name_buffer_size && type.can_be_renamed_to(*name)) {
      params.name = {};
      std::copy(name->begin(), name->end(), params.name.begin());
    }
    if (const auto value = remote_number(command, "nozzle")) params.nozzle_temperature = *value;
    if (const auto value = remote_number(command, "preheat")) params.nozzle_preheat_temperature = *value;
    if (const auto value = remote_number(command, "bed")) params.heatbed_temperature = *value;
#if HAS_FILAMENT_MATERIAL_FAMILY_PARAM()
    // Some upstream hosts call this material family a brand. Accept both wire
    // names, but persist it in the upstream base_preset field used by the UI.
    auto base = remote_value(command, "base");
    if (!base) base = remote_value(command, "material");
    if (!base) base = remote_value(command, "brand");
    if (base) {
      if (*base == "none") {
        params.base_preset = std::nullopt;
      } else {
        const auto base_type = FilamentType::from_name(*base);
        if (const auto preset = std::get_if<PresetFilamentType>(&base_type)) {
          params.base_preset = *preset;
        } else {
          SERIAL_ECHOLNPGM("echo:RME_ERROR code=invalid_filament_base");
          return true;
        }
      }
    }
#endif
#if HAS_FILAMENT_HEATBREAK_PARAM()
    if (const auto value = remote_number(command, "heatbreak")) params.heatbreak_temperature = *value;
#endif
#if HAS_CHAMBER_API()
    const auto set_optional_temperature = [&](const std::string_view key, auto &field) {
      if (const auto value = remote_number(command, key))
        field = *value < 0 ? std::nullopt : std::optional<uint8_t> { static_cast<uint8_t>(*value) };
    };
    set_optional_temperature("chamber_min", params.chamber_min_temperature);
    set_optional_temperature("chamber_max", params.chamber_max_temperature);
    set_optional_temperature("chamber_target", params.chamber_target_temperature);
    if (const auto value = remote_number(command, "filtration"); value && (*value == 0 || *value == 1)) params.requires_filtration = *value;
#endif
    if (const auto value = remote_number(command, "abrasive"); value && (*value == 0 || *value == 1)) params.is_abrasive = *value;
    if (const auto value = remote_number(command, "flexible"); value && (*value == 0 || *value == 1)) params.is_flexible = *value;
    bool visible = previous_visible;
    if (const auto requested = remote_number(command, "visible"); requested && (*requested == 0 || *requested == 1)) visible = *requested;
    const bool changed = params != previous_params || visible != previous_visible;
    if (params != previous_params) {
      // Loaded tools may still reference this shared user preset even when
      // the host has no spool selected for them. Reusing a catalog slot must
      // not turn an unrelated loaded PLA tool into ASA (or change its temps).
      // Preserve a complete per-tool copy before changing the shared preset;
      // explicit ASSIGN/M865 L commands can subsequently replace that copy.
      buddy::filament_material::preserve_loaded_preset(type, VirtualToolIndex::all(),
        [](const auto tool) { return config_store().get_filament_type(tool); },
        [&](const auto tool) {
          const FilamentType snapshot = AdHocFilamentType { tool };
          snapshot.set_parameters(previous_params);
          config_store().set_filament_type(tool, snapshot);
        });
      type.set_parameters(params);
    }
    if (visible != previous_visible) type.set_visible(visible);
    if (changed) SerialPrinting::notify_configuration("filament", "preset", true, remote_transaction(command).value_or(0));
  } else return false;
  return true;
}

static std::optional<std::array<char, filament_manufacturer::name_capacity>> remote_manufacturer_name(const std::string_view command) {
  const auto encoded = remote_value(command, "name");
  return encoded ? rme_protocol::percent_decode<filament_manufacturer::name_capacity>(*encoded) : std::nullopt;
}

static void report_remote_manufacturer_name(const std::string_view name) {
  constexpr char hex[] = "0123456789ABCDEF";
  for (const unsigned char c : name) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.') SERIAL_CHAR(c);
    else { SERIAL_CHAR('%'); SERIAL_CHAR(hex[c >> 4]); SERIAL_CHAR(hex[c & 0xf]); }
  }
}

static bool handle_remote_manufacturer_service(const std::string_view command) {
  constexpr std::string_view prefix = "@RME MANUFACTURER ";
  if (!command.starts_with(prefix)) return false;
  const auto action = command.substr(prefix.size());
  if (action.starts_with("QUERY")) {
    for (size_t slot = 0; slot < filament_manufacturer::preset_count; ++slot) {
      const auto name = filament_manufacturer::preset(slot);
      SERIAL_ECHOPGM("RME_MANUFACTURER builtin=1 slot="); SERIAL_ECHO(slot); SERIAL_ECHOPGM(" name=");
      report_remote_manufacturer_name(name); SERIAL_EOL();
    }
    for (size_t i = 0; i < filament_manufacturer::custom_slot_count; ++i) if (const auto item = filament_manufacturer::custom(i)) {
      SERIAL_ECHOPGM("RME_MANUFACTURER builtin=0 slot="); SERIAL_ECHO(i); SERIAL_ECHOPGM(" name=");
      report_remote_manufacturer_name(item->name_view()); SERIAL_EOL();
    }
    for (const auto tool : VirtualToolIndex::all()) {
      SERIAL_ECHOPGM("RME_MANUFACTURER_LOADED tool="); SERIAL_ECHO(tool.to_raw()); SERIAL_ECHOPGM(" name=");
      if (const auto item = filament_manufacturer::loaded(tool.to_raw())) report_remote_manufacturer_name(item->name_view());
      else SERIAL_ECHOPGM("none");
      SERIAL_EOL();
    }
  } else if (action.starts_with("CREATE")) {
    if (printer_lock::locked()) return true;
    const auto slot = remote_number(command, "slot");
    const auto name = remote_manufacturer_name(command);
    if (!slot || *slot < 0 || *slot >= static_cast<long>(filament_manufacturer::custom_slot_count) || !name
        || !filament_manufacturer::set_custom(*slot, name->data(), true, remote_transaction(command).value_or(0)))
      SERIAL_ECHOLNPGM("echo:RME_ERROR code=invalid_manufacturer");
  } else if (action.starts_with("DELETE")) {
    if (printer_lock::locked()) return true;
    const auto slot = remote_number(command, "slot");
    if (!slot || *slot < 0 || !filament_manufacturer::clear_custom(*slot, true, remote_transaction(command).value_or(0))) SERIAL_ECHOLNPGM("echo:RME_ERROR code=invalid_manufacturer_slot");
  } else if (action.starts_with("ASSIGN")) {
    if (printer_lock::locked()) return true;
    const auto tool = remote_number(command, "tool");
    const auto name = remote_manufacturer_name(command);
    if (!tool || *tool < 0 || static_cast<size_t>(*tool) >= VirtualToolIndex::count || !name) return true;
    const auto decoded_name = std::string_view(name->data());
    const bool is_none = decoded_name.size() == 4 && std::equal(decoded_name.begin(), decoded_name.end(), "none", [](const char lhs, const char rhs) {
      return std::tolower(static_cast<unsigned char>(lhs)) == rhs;
    });
    const uint32_t transaction = remote_transaction(command).value_or(0);
    if (is_none) filament_manufacturer::set_loaded(*tool, std::nullopt, true, transaction);
    else if (const auto item = filament_manufacturer::find(name->data())) filament_manufacturer::set_loaded(*tool, item->id, true, transaction);
    else SERIAL_ECHOLNPGM("echo:RME_ERROR code=unknown_manufacturer");
  } else return false;
  return true;
}

static bool handle_remote_machine_service(const std::string_view command) {
  constexpr std::string_view query = "@RME MACHINE QUERY";
  if (!command.starts_with("@RME MACHINE ")) return false;
  if (!command.starts_with(query)) return false;

  // HOTENDS/EXTRUDERS include Marlin's internal NoTool sentinel on a
  // toolchanger. Never expose that sentinel as a ninth INDX tool.
  SERIAL_ECHOPGM("RME_MACHINE hotends="); SERIAL_ECHO(PhysicalToolIndex::count);
  SERIAL_ECHOPGM(" logical_tools="); SERIAL_ECHO(get_num_of_enabled_tools());
  SERIAL_ECHOPGM(" tool_capacity="); SERIAL_ECHO(VirtualToolIndex::count);
  SERIAL_ECHOPGM(" tune=1 tune_delta=1");
  #if !PRINTER_IS_PRUSA_MINI()
    SERIAL_ECHOPGM(" live_controls=1");
  #endif
  #if HAS_CHAMBER_API()
    SERIAL_ECHOPGM(" live_chamber=1");
  #endif
  #if RME_HAS_INDX()
    SERIAL_ECHOPGM(" live_dock_fan=1");
  #endif
  SERIAL_ECHOPGM(" dashboard_sensors=1");
  #if HAS_LOADCELL()
    SERIAL_ECHOPGM(" pa_temperature_plan=1 pa_temperature_points=8");
  #endif
  #if !PRINTER_IS_PRUSA_MINI()
    SERIAL_ECHOPGM(" host_progress=1");
    SERIAL_ECHOPGM(" host_tool_changes=1");
    SERIAL_ECHOPGM(" mesh_area=1");
  #endif
  SERIAL_ECHOPGM(" single_nozzle="); SERIAL_ECHOLN(RME_HAS_INDX() || HOTENDS == 1 ? 1 : 0);

  // Host printer profiles need the slicer-usable build volume, not homing,
  // docking, wiping, or service travel.  Those travel limits may extend
  // beyond the sheet (CORE One X is one example) and can also use negative
  // coordinates.  Report a normalized, zero-origin printable envelope on
  // every machine.
  constexpr float printable_z =
    #if PRINTER_IS_PRUSA_MINI()
      180
    #elif PRINTER_IS_PRUSA_XL()
      360
    #elif PRINTER_IS_PRUSA_COREONE()
      270
    #else
      Z_SIZE
    #endif
  ;
  SERIAL_ECHOPGM("RME_ENVELOPE x_min=0 x_max="); SERIAL_ECHO(X_BED_SIZE);
  SERIAL_ECHOPGM(" y_min=0 y_max="); SERIAL_ECHO(Y_BED_SIZE);
  SERIAL_ECHOPGM(" z_min=0 z_max="); SERIAL_ECHOLN(printable_z);

  SERIAL_ECHOPGM("RME_LIMITS feed_x="); SERIAL_ECHO(planner.settings.max_feedrate_mm_s[X_AXIS]);
  SERIAL_ECHOPGM(" feed_y="); SERIAL_ECHO(planner.settings.max_feedrate_mm_s[Y_AXIS]);
  SERIAL_ECHOPGM(" feed_z="); SERIAL_ECHOLN(planner.settings.max_feedrate_mm_s[Z_AXIS]);
  return true;
}

static bool handle_remote_stats_service(const std::string_view command) {
  constexpr std::string_view query = "@RME STATS QUERY";
  if (!command.starts_with("@RME STATS ")) return false;
  if (!command.starts_with(query)) return false;

  auto &odometer = Odometer_s::instance();
  const float distance_x_m = odometer.get_axis(Odometer_s::axis_t::X);
  const float distance_y_m = odometer.get_axis(Odometer_s::axis_t::Y);
  const float distance_z_m = odometer.get_axis(Odometer_s::axis_t::Z);

  SERIAL_ECHOPGM("RME_STATS distance_x_m="); SERIAL_ECHO(distance_x_m);
  SERIAL_ECHOPGM(" distance_y_m="); SERIAL_ECHO(distance_y_m);
  SERIAL_ECHOPGM(" distance_z_m="); SERIAL_ECHO(distance_z_m);
  SERIAL_ECHOPGM(" distance_total_m="); SERIAL_ECHO(distance_x_m + distance_y_m + distance_z_m);
  SERIAL_ECHOPGM(" extruded_m="); SERIAL_ECHO(odometer.get_extruded_all());
  SERIAL_ECHOPGM(" print_time_s="); SERIAL_ECHO(odometer.get_time());
  SERIAL_ECHOPGM(" current_print_time_s="); SERIAL_ECHO(marlin_vars().print_duration.get());
  SERIAL_ECHOPGM(" jobs_started="); SERIAL_ECHOLN(config_store().job_id.get());

  SERIAL_ECHOPGM("RME_STATS_OPERATIONS tool_picks="); SERIAL_ECHO(odometer.get_toolpick_all());
  SERIAL_ECHOPGM(" mmu_changes="); SERIAL_ECHO(odometer.get_mmu_changes());
#if HAS_CHAMBER_FILTRATION_API()
  SERIAL_ECHOPGM(" filtering_time_s="); SERIAL_ECHO(config_store().chamber_filter_time_used_s.get());
#else
  SERIAL_ECHOPGM(" filtering_time_s=0");
#endif
#if RME_HAS_WASTEBIN_FILL_TRACKING()
  SERIAL_ECHOPGM(" wastebin_pellets="); SERIAL_ECHO(odometer.get_wastebin_droppings());
#endif
  SERIAL_EOL();

  SERIAL_ECHOPGM("RME_STATS_FAILURES crash_x="); SERIAL_ECHO(config_store().crash_count_x.get());
  SERIAL_ECHOPGM(" crash_y="); SERIAL_ECHO(config_store().crash_count_y.get());
  SERIAL_ECHOPGM(" power_panics="); SERIAL_ECHO(config_store().power_panics_count.get());
#if HAS_MMU2()
  SERIAL_ECHOPGM(" mmu_load_since_reset="); SERIAL_ECHO(config_store().mmu2_load_fails.get());
  SERIAL_ECHOPGM(" mmu_load_total="); SERIAL_ECHO(config_store().mmu2_total_load_fails.get());
  SERIAL_ECHOPGM(" mmu_general_since_reset="); SERIAL_ECHO(config_store().mmu2_fails.get());
  SERIAL_ECHOPGM(" mmu_general_total="); SERIAL_ECHO(config_store().mmu2_total_fails.get());
#endif
  SERIAL_EOL();

  // Make connection-time and transfer-time memory regressions observable to a
  // host without enabling a debugger or allocating a diagnostic buffer.
  SERIAL_ECHOPGM("RME_STATS_MEMORY heap_free="); SERIAL_ECHO(xPortGetFreeHeapSize());
  SERIAL_ECHOPGM(" heap_total="); SERIAL_ECHOLN(heap_total_size());
  return true;
}

static bool handle_dialog_service_response(const char *command);

static void report_remote_session() {
  // Avoid the generic word "active": host state parsers can otherwise mistake
  // this communications lease for printer activity.
  SERIAL_ECHOPGM("RME_SESSION lease=");
  SERIAL_ECHO(serial_remote_control::session_active() ? 1 : 0);
#if HAS_TOOL_MAPPING() && HAS_SPOOL_JOIN()
  SERIAL_ECHOPGM(" tool_review=1");
#endif
#if HAS_FILAMENT_MATERIAL_FAMILY_PARAM()
  SERIAL_ECHOPGM(" material_repair=1");
#endif
  SERIAL_ECHOPGM(" printer_state=");
  SERIAL_ECHO(serial_remote_control::printer_state_name());
#if HAS_SERIAL_PRINT()
  #if RME_HAS_WASTEBIN_FILL_TRACKING()
  SERIAL_ECHOPGM(" wastebin=1");
  #endif
  SERIAL_ECHOPGM(" preflight=1 serial_prepare=1 preparing=");
  SERIAL_ECHO(marlin_server::serial_print_preparing() ? 1 : 0);
#endif
  SERIAL_ECHOPGM(" pause_phase=");
  SERIAL_ECHO(marlin_server::serial_pause_phase(marlin_vars().print_state));
#if HAS_CRASH_DETECTION() && HAS_SERIAL_PRINT()
  SERIAL_ECHOPGM(" collision_recovery=1 collision_monitoring=");
  SERIAL_ECHO(buddy::serial_collision::monitoring_available() ? 1 : 0);
#endif
  const auto active_tool = rme_active_tool::snapshot(VirtualToolIndex::currently_selected());
  SERIAL_ECHOPGM(" active_tool=");
  if (active_tool.selected) {
    SERIAL_ECHO(active_tool.index);
  } else {
    SERIAL_ECHOPGM("none");
  }
  SERIAL_ECHOPGM(" legacy=");
  SERIAL_ECHO(serial_remote_control::legacy_notifications_enabled() ? 1 : 0);
  SERIAL_ECHOLNPGM(" preferred_baud=1000000 fallback_baud=250000,230400,115200");
}

static bool handle_remote_session_service(const std::string_view command) {
  constexpr std::string_view prefix = "@RME SESSION ";
  if (!command.starts_with(prefix)) {
    return false;
  }
  const auto action = command.substr(prefix.size());
  if (action.starts_with("OPEN")) {
    const auto events = remote_number(command, "events").value_or(0x0f);
    const auto legacy = remote_number(command, "legacy").value_or(0);
    if (events < 0 || events > 0x1f || (legacy != 0 && legacy != 1)) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR code=invalid_session_options");
      return true;
    }
    serial_remote_control::open_session(static_cast<uint8_t>(events), legacy == 1);
    tune_delta.reset();
    report_remote_session();
#if HAS_SERIAL_PRINT()
  } else if (rme_protocol::action_is(action, "PREPARE") || rme_protocol::action_is(action, "RELEASE") || rme_protocol::action_is(action, "ABORT")) {
    const auto id = rme_protocol::unsigned_number(command, "id");
    const auto checked = rme_protocol::value(command, "checked");
    const bool accepted = id && serial_remote_control::session_active()
      && (!checked || (*checked == "1" && (rme_preflight::ready(*id) || marlin_server::serial_print_preparing())))
      && (rme_protocol::action_is(action, "PREPARE") ? marlin_server::serial_print_prepare(*id)
                             : marlin_server::serial_print_release_preparation(*id, rme_protocol::action_is(action, "ABORT")));
    if (!accepted) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=startup code=stale_or_busy");
    }
    SERIAL_ECHOPGM("RME_STARTUP id=");
    SERIAL_ECHO(id.value_or(0));
    SERIAL_ECHOPGM(" action=");
    SERIAL_ECHO(rme_protocol::action_is(action, "PREPARE") ? "PREPARE" : rme_protocol::action_is(action, "RELEASE") ? "RELEASE"
                                                            : "ABORT");
    SERIAL_ECHOPGM(" accepted=");
    SERIAL_ECHOLN(accepted ? 1 : 0);
    report_remote_session();
#endif
  } else if (action.starts_with("KEEPALIVE")) {
    serial_remote_control::keepalive_session();
    report_remote_session();
  } else if (action.starts_with("QUERY")) {
    report_remote_session();
  } else if (action.starts_with("CLOSE")) {
    serial_remote_control::close_session();
    report_remote_session();
  } else {
    return false;
  }
  return true;
}

#if HAS_TOOL_MAPPING() && HAS_SPOOL_JOIN()
static rme_tool_review::State remote_review;

static bool remote_review_in_front() {
  return marlin_server::is_current_phase(PhasesPrintPreview::tools_mapping, true);
}

static uint32_t remote_review_revision() {
  uint32_t hash = 2166136261u;
  const auto add = [&](uint8_t value) { hash = (hash ^ value) * 16777619u; };
  add(tool_mapper.is_enabled());
  for (uint8_t i = 0; i < GcodeToolIndex::count; ++i) add(tool_mapper.to_virtual(i, true));
  add(spool_join.get_num_joins());
  for (uint8_t i = 0; i < spool_join.get_num_joins(); ++i) {
    const auto join = spool_join.get_join_nr(i);
    add(join.spool_1); add(join.spool_2);
  }
  return hash;
}

static void report_remote_review() {
  if (remote_review.phase == rme_tool_review::Phase::submitted)
    remote_review.revision = remote_review_revision();
  SERIAL_ECHOPGM("RME_REVIEW id="); SERIAL_ECHO(remote_review.id);
  SERIAL_ECHOPGM(" state="); SERIAL_ECHO(rme_tool_review::name(remote_review.phase));
  SERIAL_ECHOPGM(" revision="); SERIAL_ECHO(remote_review.revision);
  if (remote_review.phase == rme_tool_review::Phase::submitted) {
    SERIAL_ECHOPGM(" enabled="); SERIAL_ECHO(tool_mapper.is_enabled() ? 1 : 0);
    SERIAL_ECHOPGM(" mapping=");
    for (uint8_t i = 0; i < GcodeToolIndex::count; ++i) {
      if (i) SERIAL_CHAR(',');
      SERIAL_ECHO(tool_mapper.to_virtual(i, true));
    }
    SERIAL_ECHOPGM(" joins=");
    if (!spool_join.get_num_joins()) SERIAL_ECHOPGM("none");
    for (uint8_t i = 0; i < spool_join.get_num_joins(); ++i) {
      if (i) SERIAL_CHAR(',');
      const auto join = spool_join.get_join_nr(i);
      SERIAL_ECHO(join.spool_1); SERIAL_CHAR(':'); SERIAL_ECHO(join.spool_2);
    }
  }
  SERIAL_EOL();
}

static void remote_review_close(rme_tool_review::Phase next) {
  if (remote_review.phase == rme_tool_review::Phase::editing && marlin_server::is_current_phase(PhasesPrintPreview::tools_mapping, false))
    marlin_server::fsm_destroy(ClientFSM::PrintPreview);
  remote_review.phase = next;
  remote_review.revision = remote_review_revision();
  report_remote_review();
}

static void remote_review_tick() {
  if (!remote_review.active()) return;
  if (!serial_remote_control::session_active() || printer_lock::locked() || !marlin_server::printer_idle() || marlin_server::serial_print_active()) {
    remote_review_close(rme_tool_review::Phase::cancelled);
    return;
  }
  #if HAS_SERIAL_PRINT()
  if (remote_review.phase == rme_tool_review::Phase::checking) {
    if (rme_preflight::ready(remote_review.id)) {
      remote_review_close(remote_review.revision == remote_review_revision() ? rme_tool_review::Phase::submitted : rme_tool_review::Phase::cancelled);
    } else if (!rme_preflight::pending()) {
      remote_review_close(rme_tool_review::Phase::cancelled);
    }
    return;
  }
  #endif
  if (remote_review.phase != rme_tool_review::Phase::editing || !remote_review_in_front()) return;
  const auto response = marlin_server::get_response_from_phase(PhasesPrintPreview::tools_mapping);
  if (response == Response::Print) remote_review_close(rme_tool_review::Phase::submitted);
  else if (response == Response::Abort) remote_review_close(rme_tool_review::Phase::cancelled);
}

static bool handle_remote_review_service(const std::string_view command) {
  constexpr std::string_view prefix = "@RME REVIEW ";
  if (!command.starts_with(prefix)) return false;
  const auto action = command.substr(prefix.size());
  const auto id = remote_number(command, "id");
  if (rme_protocol::action_is(action, "QUERY")) {
    #if HAS_SERIAL_PRINT()
    rme_preflight::report_mapping_check();
    #endif
    report_remote_review();
    return true;
  }
  if (!id || *id <= 0 || *id > INT32_MAX || !serial_remote_control::session_active()) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=tool_review code=invalid_id_or_session");
    return true;
  }
  if (rme_protocol::action_is(action, "BEGIN")) {
    if (remote_review.matches(*id)) { report_remote_review(); return true; }
    // Initial configuration is part of BEGIN, not a separate RESET/SET batch:
    // retrying a blocked/lost BEGIN must never erase live LCD edits or joins.
    const auto mapping = rme_protocol::value(command, "mapping");
    const auto enabled = remote_number(command, "enabled");
    uint8_t assigned = 0;
    if (mapping) {
      bool valid = enabled && (*enabled == 0 || *enabled == 1) && mapping->size() == GcodeToolIndex::count * 2 - 1;
      for (size_t i = 0; valid && i < GcodeToolIndex::count; ++i) {
        const auto digit = (*mapping)[i * 2];
        const uint8_t tool = digit - '0';
        valid = digit >= '0' && tool < VirtualToolIndex::count && !(assigned & (1u << tool))
          && (!i || (*mapping)[i * 2 - 1] == ',');
        if (valid) assigned |= uint8_t(1u << tool);
      }
      if (!valid) {
        SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=tool_review code=invalid_mapping");
        return true;
      }
    }
    // A previous result screen must not block every subsequent print review.
    // This only dismisses terminal print FSMs; safety dialogs remain blocking.
    #if HAS_SERIAL_PRINT()
    const auto checked = rme_protocol::value(command, "checked");
    if ((checked && *checked != "1") || ((checked || rme_preflight::pending()) && !rme_preflight::ready(*id))) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=tool_review code=preflight_required");
      return true;
    }
    #endif
    marlin_server::dismiss_print_result();
    const bool has_fsm = marlin_server::has_open_fsm();
    if (printer_lock::locked() || !marlin_server::printer_idle() || marlin_server::serial_print_active() || has_fsm || !remote_review.begin(*id)) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=tool_review code=printer_busy");
      return true;
    }
    #if HAS_SERIAL_PRINT()
    if (!rme_preflight::ready(*id))
    #endif
      GCodeInfo::getInstance().reset_info();
    if (mapping) {
      for (uint8_t i = 0; i < GcodeToolIndex::count; ++i)
        tool_mapper.set_mapping(i, (*mapping)[i * 2] - '0');
      tool_mapper.set_enable(*enabled);
    }
    spool_join.reset();
  } else if (!remote_review.matches(*id)) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=tool_review code=stale_id");
    return true;
  } else if (!rme_protocol::action_is(action, "CANCEL") && (printer_lock::locked() || !marlin_server::printer_idle() || marlin_server::serial_print_active())) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=tool_review code=printer_busy");
    return true;
  } else if (rme_protocol::action_is(action, "TOOL") && remote_review.phase == rme_tool_review::Phase::loading) {
    const auto logical = remote_number(command, "logical");
    const auto material = rme_protocol::value(command, "material");
    if (!logical || *logical < 0 || size_t(*logical) >= GcodeToolIndex::count || !material || material->size() >= filament_name_buffer_size) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=tool_review code=invalid_tool");
      return true;
    }
    GCodeInfo::getInstance().set_serial_review_tool(GcodeToolIndex::from_raw(*logical), *material);
    remote_review.used |= uint8_t(1u << *logical);
  } else if (rme_protocol::action_is(action, "SHOW") && remote_review.phase == rme_tool_review::Phase::loading && remote_review.used && !marlin_server::has_open_fsm()) {
    remote_review.phase = rme_tool_review::Phase::editing;
    marlin_server::fsm_create(PhasesPrintPreview::tools_mapping, { 1, ++remote_review.generation, 0, 0 });
  } else if (rme_protocol::action_is(action, "SUBMIT") && remote_review.phase == rme_tool_review::Phase::editing && remote_review_in_front()) {
    // Consume an LCD decision queued before a simultaneous web submit.
    remote_review_tick();
    if (remote_review.phase != rme_tool_review::Phase::editing) return true;
    #if HAS_SERIAL_PRINT()
    // LCD Print already ran gui_confirm_all_incompatibilities. A web
    // selection must pass the same tool-specific report before submission.
    if (rme_preflight::ready(*id)) {
      marlin_server::fsm_destroy(ClientFSM::PrintPreview);
      remote_review.phase = rme_tool_review::Phase::checking;
      remote_review.revision = remote_review_revision();
      if (rme_preflight::check_mapping(*id)) {
        report_remote_review();
        return true;
      }
    }
    #endif
    remote_review_close(rme_tool_review::Phase::submitted);
    return true;
  } else if (rme_protocol::action_is(action, "COMMIT")) {
    if (remote_review.phase == rme_tool_review::Phase::complete) { report_remote_review(); return true; }
    const bool has_fsm = marlin_server::has_open_fsm();
    const auto revision = rme_protocol::unsigned_number(command, "revision");
    if (has_fsm || !revision || !remote_review.commit(*id, *revision, remote_review_revision())) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=tool_review code=stale_revision");
      report_remote_review();
      return true;
    }
    #if HAS_SERIAL_PRINT()
    rme_preflight::mapping_committed(*id);
    #endif
  } else if (rme_protocol::action_is(action, "REJECT") && remote_review.phase == rme_tool_review::Phase::submitted && !marlin_server::has_open_fsm()) {
    remote_review.phase = rme_tool_review::Phase::editing;
    marlin_server::fsm_create(PhasesPrintPreview::tools_mapping, { 2, ++remote_review.generation, 0, 0 });
  } else if (rme_protocol::action_is(action, "CANCEL") && remote_review.active()) {
    remote_review_close(rme_tool_review::Phase::cancelled);
    return true;
  }
  report_remote_review();
  return true;
}
#endif

static bool handle_remote_toolmap_service(const std::string_view command) {
  if (!command.starts_with("@RME TOOLMAP ")) return false;
#if HAS_TOOL_MAPPING()
  const auto action = command.substr(13);
  if (action.empty()) return false;
  if (action[0] == 'Q') {
    rme_report_tool_mapping();
  } else if (action[0] == 'S') {
    const auto logical = remote_number(command, "logical");
    const auto physical = remote_number(command, "physical");
    if (logical && physical && *logical >= 0 && static_cast<size_t>(*logical) < GcodeToolIndex::count
        && *physical >= 0 && static_cast<size_t>(*physical) < VirtualToolIndex::count)
      tool_mapper.set_mapping(*logical, *physical);
  } else if (action[0] == 'E') {
    if (const auto value = remote_number(command, "value"); value && (*value == 0 || *value == 1)) tool_mapper.set_enable(*value);
  } else if (action[0] == 'R') {
    tool_mapper.reset();
  } else {
    return false;
  }
  return true;
#else
  SERIAL_ECHOLNPGM("echo:RME_ERROR code=unsupported feature=tool_mapping");
  return true;
#endif
}

static bool handle_remote_spool_join_service(const std::string_view command) {
  constexpr std::string_view prefix = "@RME SPOOLJOIN ";
  if (!command.starts_with(prefix)) return false;
#if HAS_SPOOL_JOIN()
  const auto action = command.substr(prefix.size());
  if (rme_protocol::action_is(action, "QUERY")) {
    const uint8_t count = spool_join.get_num_joins();
    SERIAL_ECHOPGM("RME_SPOOLJOIN count="); SERIAL_ECHOLN(count);
    for (uint8_t index = 0; index < count; ++index) {
      const auto join = spool_join.get_join_nr(index);
      SERIAL_ECHOPGM("RME_SPOOLJOIN_ENTRY index="); SERIAL_ECHO(index);
      SERIAL_ECHOPGM(" from="); SERIAL_ECHO(join.spool_1);
      SERIAL_ECHOPGM(" to="); SERIAL_ECHOLN(join.spool_2);
    }
    return true;
  }
  if (rme_protocol::action_is(action, "ADD") || rme_protocol::action_is(action, "SET")) {
    const auto from = remote_number(command, "from");
    const auto to = remote_number(command, "to");
    if (!from || !to || !rme_spool_join::valid_pair(*from, *to, VirtualToolIndex::count)) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=spool_join code=invalid_join");
      return true;
    }
    if (!spool_join.add_join(static_cast<uint8_t>(*from), static_cast<uint8_t>(*to))) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=spool_join code=invalid_join");
      return true;
    }
    SerialPrinting::notify_configuration("spooljoin", "joins", true, remote_transaction(command).value_or(0));
    return true;
  }
  if (rme_protocol::action_is(action, "RESET")) {
    spool_join.reset();
    SerialPrinting::notify_configuration("spooljoin", "joins", true, remote_transaction(command).value_or(0));
    return true;
  }
  return false;
#else
  SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=spool_join code=unsupported feature=spool_join");
  return true;
#endif
}

static void report_remote_dock_settings() {
#if RME_HAS_INDX()
  const float tolerance_x = indx_dock_tolerance::sanitize(config_store().indx_dock_tolerance_x_mm.get(), indx_dock_tolerance::default_x_mm);
  const float tolerance_y = indx_dock_tolerance::sanitize(config_store().indx_dock_tolerance_y_mm.get(), indx_dock_tolerance::default_y_mm);
  SERIAL_ECHOPGM("RME_DOCK tolerance_x="); SERIAL_ECHO(tolerance_x);
  SERIAL_ECHOPGM(" tolerance_y="); SERIAL_ECHOLN(tolerance_y);
#endif
}

static bool handle_remote_dock_service(const std::string_view command) {
  constexpr std::string_view prefix = "@RME DOCK ";
  if (!command.starts_with(prefix)) return false;
#if RME_HAS_INDX()
  const auto action = command.substr(prefix.size());
  if (rme_protocol::action_is(action, "QUERY")) {
    report_remote_dock_settings();
    return true;
  }
  if (!rme_protocol::action_is(action, "SET")) return false;
  if (printer_lock::locked() || !marlin_server::printer_idle()) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=dock code=printer_busy");
    return true;
  }
  const auto tolerance_x = remote_decimal(command, "tolerance_x");
  const auto tolerance_y = remote_decimal(command, "tolerance_y");
  if ((!tolerance_x && !tolerance_y)
      || (tolerance_x && (*tolerance_x < indx_dock_tolerance::minimum_mm || *tolerance_x > indx_dock_tolerance::maximum_mm))
      || (tolerance_y && (*tolerance_y < indx_dock_tolerance::minimum_mm || *tolerance_y > indx_dock_tolerance::maximum_mm))) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=dock code=invalid_tolerance min=0.5 max=5.0");
    return true;
  }
  if (tolerance_x) config_store().indx_dock_tolerance_x_mm.set(*tolerance_x);
  if (tolerance_y) config_store().indx_dock_tolerance_y_mm.set(*tolerance_y);
  report_remote_dock_settings();
  SerialPrinting::notify_configuration("dock", "tolerance", true, remote_transaction(command).value_or(0));
  return true;
#else
  SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=dock code=unsupported feature=indx");
  return true;
#endif
}

static bool handle_remote_indx_service(const std::string_view command) {
  constexpr std::string_view prefix = "@RME INDX ";
  if (!command.starts_with(prefix)) return false;
#if RME_HAS_INDX()
  if (!command.substr(prefix.size()).starts_with("SLOT SELECT")) return false;
  const auto slot = remote_number(command, "slot");
  if (!slot || *slot < 0 || static_cast<size_t>(*slot) >= PhysicalToolIndex::count) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=indx_slot_selection code=invalid_slot");
    return true;
  }
  const auto selected = PhysicalToolIndex::from_raw(static_cast<uint8_t>(*slot));
  bool selection_active = false;
  marlin_vars().peek_fsm_states([&](const fsm::States &states) {
    const auto top = states.get_top();
    selection_active = top && top->fsm_type == ClientFSM::NozzleMismatch
      && top->data.GetPhase() == std::to_underlying(PhaseNozzleMismatch::dock_selection);
  });
  if (!selection_active) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=indx_slot_selection code=no_active_selection");
    return true;
  }
  // Match the local dock-selection screen: normally offer enabled docks, but
  // permit every physical dock when none is configured yet after reset.
  if (!selected.is_enabled() && PhysicalToolIndex::enabled_range_size() != 0) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=indx_slot_selection code=disabled_slot");
    return true;
  }
  marlin_server::set_response(EncodedFSMResponse {
    .response = FSMResponseVariant::make<uint8_t>(selected.to_raw()),
    .fsm_and_phase = PhaseNozzleMismatch::dock_selection,
  });
  return true;
#else
  SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=indx code=unsupported feature=indx");
  return true;
#endif
}

// Fixed-size streaming snapshot: no JSON, heap allocation, event history, or
// queued GUI requests. Local Tune changes and serial overrides share this state.
template<class T> static void rme_tune_field(const char *key, T value) {
  // Small integer fields share the int serializer instead of instantiating
  // identical output routines for every PWM/settings integer width. Wider
  // values retain their type so unsigned progress sentinels are not narrowed.
  if constexpr (sizeof(T) < sizeof(int)) {
    rme_tune_field(key, static_cast<int>(value));
  } else {
    if (!tune_delta.changed(key, static_cast<int64_t>(value))) return;
    SERIAL_CHAR(' '); SERIAL_ECHO(key); SERIAL_CHAR('='); SERIAL_ECHO(value);
  }
}

static void rme_report_fan_state() {
  // Commanded PWM is authoritative; RPM is a different measurement and must
  // not be used to reconstruct a requested fan percentage on the host.
  rme_tune_field("fan", thermalManager.print_fan_speed);
  #if RME_HAS_INDX()
  rme_tune_field("dock_fan", Fans::dock_fan().get_pwm());
  #else
  rme_tune_field("dock_fan", -1);
  #endif
}

// Read cached hardware state only: no setters or synchronous bus transactions.
static void rme_report_sensor_temperature(const char *key, float value) {
  const bool known = std::isfinite(value) && value != -1.0f && value > -100 && value < 500;
  if (!tune_delta.changed(key, known ? int64_t(std::lround(value * 100)) : INT64_MIN)) return;
  SERIAL_CHAR(' '); SERIAL_ECHO(key); SERIAL_CHAR('=');
  // TempInfo uses -1 C as the uninitialized sentinel, not a measurement.
  if (known) SERIAL_ECHO(value);
  else SERIAL_ECHOPGM("unknown");
}

static void rme_report_sensor_state() {
  auto fan_tool = PhysicalToolIndex::currently_selected_opt();
  #if RME_HAS_INDX()
  // INDX's head fans are shared by all docks and exist while all nozzles park.
  fan_tool = buddy::puppies::indx.get_temps_valid() ? std::optional(PhysicalToolIndex::from_raw(0)) : std::nullopt;
  rme_tune_field("dock_rpm", Fans::dock_fan().get_rpm_measured() ? int(Fans::dock_fan().get_actual_rpm()) : -1);
  #endif
  rme_tune_field("heatbreak_pwm", fan_tool ? int(Fans::heat_break(*fan_tool).get_pwm()) : -1);
  rme_tune_field("heatbreak_rpm", fan_tool && Fans::heat_break(*fan_tool).get_rpm_measured() ? int(Fans::heat_break(*fan_tool).get_actual_rpm()) : -1);
  rme_tune_field("part_fan_rpm", fan_tool && Fans::print(*fan_tool).get_rpm_measured() ? int(Fans::print(*fan_tool).get_actual_rpm()) : -1);
  rme_report_sensor_temperature("buddy_mcu", AdcGet::getMCUTemp());
  #if HAS_TEMP_BOARD
  rme_report_sensor_temperature("buddy_board", thermalManager.degBoard());
  #endif
  #if HAS_TEMP_HEATBREAK
  const auto tool = PhysicalToolIndex::currently_selected_opt();
  rme_report_sensor_temperature("heatbreak_temp", tool ? thermalManager.degHeatbreak(*tool) : NAN);
  #endif
  #if RME_HAS_INDX()
  const bool head_valid = buddy::puppies::indx.get_temps_valid();
  rme_report_sensor_temperature("head_mcu", head_valid ? buddy::puppies::indx.get_mcu_temperature() : NAN);
  rme_report_sensor_temperature("head_board", head_valid ? buddy::puppies::indx.get_board_temperature() : NAN);
  rme_report_sensor_temperature("head_ambient", head_valid ? buddy::puppies::indx.get_tpis_ambient_temperature() : NAN);
  #elif HAS_TOOLCHANGER()
  if (fan_tool && buddy::puppies::dwarfs[*fan_tool].is_enabled()) {
    rme_report_sensor_temperature("head_mcu", buddy::puppies::dwarfs[*fan_tool].get_mcu_temperature());
    rme_report_sensor_temperature("head_board", buddy::puppies::dwarfs[*fan_tool].get_board_temperature());
  } else {
    rme_report_sensor_temperature("head_mcu", NAN);
    rme_report_sensor_temperature("head_board", NAN);
  }
  #endif
  #if HAS_CHAMBER_API()
  rme_report_sensor_temperature("chamber_temp", buddy::chamber().current_temperature().value_or(NAN));
  #endif
  #if HAS_CPU_FAN()
  rme_tune_field("controller_fan_pwm", Fans::cpu().get_pwm());
  rme_tune_field("controller_fan_rpm", Fans::cpu().get_rpm_measured() ? int(Fans::cpu().get_actual_rpm()) : -1);
  #endif
}

static bool handle_remote_tune_service(const std::string_view command) {
  if (command.starts_with("@RME CLEANER SET")) {
    #if RME_HAS_INDX()
    if (!serial_remote_control::session_active() || printer_lock::locked()) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=cleaner code=locked_or_no_session");
      return true;
    }
    if (command != "@RME CLEANER SET entry_only=0" && command != "@RME CLEANER SET entry_only=1") {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=cleaner code=invalid_argument");
      return true;
    }
    config_store().indx_entry_only_pellet_ejection.set(command.back() == '1');
    SERIAL_ECHOLNPGM("RME_CLEANER accepted=1");
    #else
    // Share the existing INDX-unsupported record on flash-constrained MINI.
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=indx code=unsupported feature=indx");
    #endif
    return true;
  }
  if (command.starts_with("@RME CHAMBER JOB ")) {
    #if HAS_XBUDDY_EXTENSION()
    if (!serial_remote_control::session_active() || printer_lock::locked()
        || !(marlin_server::serial_print_active() || marlin_vars().print_state.get() == marlin_server::State::SerialPrintInit)) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=chamber code=no_serial_job_or_locked");
    } else if (command == "@RME CHAMBER JOB allow_cooling=0" || command == "@RME CHAMBER JOB allow_cooling=1") {
      buddy::chamber_material::serial_job.report(command.back() == '1');
      SERIAL_ECHOLNPGM("RME_CHAMBER job_accepted=1");
    } else {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=chamber code=invalid_argument");
    }
    #else
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=chamber code=unsupported");
    #endif
    return true;
  }
  if (command.starts_with("@RME CHAMBER SET ")) {
    if (!serial_remote_control::session_active() || printer_lock::locked()) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=chamber code=locked_or_no_session");
      return true;
    }
    const auto material = rme_protocol::unsigned_number(command, "material_cooling");
    const auto print_filter = rme_protocol::unsigned_number(command, "print_filter");
    const auto post_filter = rme_protocol::unsigned_number(command, "post_filter");
    // One explicit field per command; reject malformed/unknown/extra arguments
    // before mutating persistent settings.
    const auto valid = [&](std::string_view name, const auto &value) {
      const auto argument = command.substr(17);
      return value && *value <= 1 && argument.size() == name.size() + 2
        && argument.starts_with(name) && argument[name.size()] == '=' && argument.back() == '0' + *value;
    };
    #if HAS_XBUDDY_EXTENSION()
    if (valid("material_cooling", material)) {
      config_store().xbe_material_chamber_cooling.set(*material != 0);
    } else
    #endif
    #if HAS_CHAMBER_FILTRATION_API()
    if (valid("print_filter", print_filter)) {
      config_store().chamber_print_filtration_enable.set(*print_filter != 0);
    } else if (valid("post_filter", post_filter)) {
      config_store().chamber_post_print_filtration_enable.set(*post_filter != 0);
    } else
    #endif
    {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=chamber code=invalid_or_unsupported_setting");
      return true;
    }
    SERIAL_ECHOLNPGM("RME_CHAMBER accepted=1");
    return true;
  }
  if (command != "@RME TUNE QUERY" && !command.starts_with("@RME TUNE QUERY since=")) return false;
  const auto since = rme_protocol::unsigned_number(command, "since");
  if (command != "@RME TUNE QUERY" && !since) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=tune code=invalid_since");
    return true;
  }
  SERIAL_ECHOPGM("RME_TUNE delta="); SERIAL_ECHO(tune_delta.begin(since) ? 1 : 0);
  SERIAL_ECHOPGM(" seq="); SERIAL_ECHO(tune_delta.sequence());
  rme_tune_field("speed", marlin_vars().print_speed.get());
  rme_report_fan_state();
  rme_report_sensor_state();
  #if RME_HAS_WASTEBIN_FILL_TRACKING()
  const auto &bucket = WastebinWatcher::instance();
  // 9.2 counts volume in pellet equivalents, including fractional deposits.
  rme_tune_field("bucket_tenths", static_cast<uint32_t>(std::clamp(bucket.fill_level(), 0.f, 1'000'000.f) * 10.f + .5f));
  rme_tune_field("bucket_capacity", bucket.capacity());
  rme_tune_field("bucket_threshold", bucket.pause_threshold());
  #endif
  #if XL_ENCLOSURE_SUPPORT()
  const auto enclosure = xl_enclosure.fan_target_pwm();
  rme_tune_field("enclosure_min_pwm", xl_enclosure.is_enabled() ? (enclosure ? int(enclosure->value) : -1) : -2);
  #endif
  #if HAS_HTCONTROLLER()
  const auto &chamber = buddy::chamber();
  const bool installed = chamber.backend() == buddy::Chamber::Backend::htcontroller;
  const auto heater_fans = chamber.heater_fan_pwm();
  rme_tune_field("chamber_heater", installed ? 1 : 0);
  rme_tune_field("heater_held", chamber.heater_held() ? 1 : 0);
  rme_tune_field("heater_fault", chamber.heater_fault_reported() ? 1 : 0);
  rme_tune_field("heater_fan_pwm", installed ? (heater_fans ? int(heater_fans->value) : -1) : -2);
  rme_tune_field("chamber_limit", int(chamber.capabilities().max_temp.value_or(0)));
  #endif
  rme_tune_field("progress_percent", marlin_vars().sd_percent_done.get());
  rme_tune_field("progress_remaining", marlin_vars().time_to_end.get());
  #if HAS_SERIAL_PRINT()
  uint8_t host_percent = 0;
  rme_tune_field("host_percent", SerialPrinting::host_progress_percent(host_percent, ticks_ms()) ? int(host_percent) : -1);
  #else
  rme_tune_field("host_percent", -1);
  #endif
  rme_tune_field("stealth", config_store().stealth_mode.get() ? 1 : 0);
  #if RME_HAS_INDX()
  rme_tune_field("pellet_ejection_entry_only", config_store().indx_entry_only_pellet_ejection.get() ? 1 : 0);
  #endif
  #if PRINTER_IS_PRUSA_MK4() || PRINTER_IS_PRUSA_COREONE() || PRINTER_IS_PRUSA_COREONEL() || PRINTER_IS_PRUSA_XL() || PRINTER_IS_PRUSA_iX()
  rme_tune_field("auto_pa", config_store().auto_pa_mode.get());
  #endif
#if HAS_SIDE_LEDS()
  rme_tune_field("printing", leds::SideStripHandler::instance().chamber_print_active() ? 1 : 0);
#else
  rme_tune_field("printing", marlin_server::is_printing_state(marlin_vars().print_state.get()) || marlin_server::is_extended_paused_state(marlin_vars().print_state.get()) || marlin_server::serial_print_active() ? 1 : 0);
#endif
#if HAS_SIDE_LEDS()
  rme_tune_field("light", leds::SideStripHandler::instance().chamber_mode());
#else
  rme_tune_field("light", -1);
#endif
  const auto lights = serial_remote_control::light_status();
  rme_tune_field("lcd", lights.current_screen < 0 ? -1 : lights.current_screen > 0 ? 1 : 0);
  rme_tune_field("screen_print", lights.print_screen);
  rme_tune_field("chamber_print", lights.print_chamber);
  rme_tune_field("status_print", lights.print_status);
  #if HAS_XBUDDY_EXTENSION()
  rme_tune_field("material_cooling", config_store().xbe_material_chamber_cooling.get() ? 1 : 0);
  #endif
  #if HAS_CHAMBER_FILTRATION_API()
  rme_tune_field("print_filter", config_store().chamber_print_filtration_enable.get() ? 1 : 0);
  rme_tune_field("post_filter", config_store().chamber_post_print_filtration_enable.get() ? 1 : 0);
  #endif
  for (const auto tool : VirtualToolIndex::all()) {
    const char key[] { 'F', char('0' + tool.to_raw()), '\0' };
    rme_tune_field(key, marlin_vars().virtual_tools[tool].flow_factor.get());
  }
  SERIAL_EOL();
#if HAS_TOOL_MAPPING()
  uint64_t mapping_snapshot = tool_mapper.is_enabled() ? 1 : 0;
  for (uint8_t i = 0; i < GcodeToolIndex::count; ++i) {
    mapping_snapshot |= uint64_t(tool_mapper.to_virtual(i, true) & 0xf) << (1 + 4 * i);
  }
  if (tune_delta.changed("toolmap", mapping_snapshot)) rme_report_tool_mapping();
#endif
  return true;
}

static bool handle_remote_mesh_area(const std::string_view command) {
  #if PRINTER_IS_PRUSA_MINI()
  return false;
  #else
  if (!command.starts_with("@RME MESH SET ")) return false;
  const auto x = remote_decimal(command, "x");
  const auto y = remote_decimal(command, "y");
  const auto w = remote_decimal(command, "width");
  const auto h = remote_decimal(command, "height");
  if (!serial_remote_control::session_active() || !marlin_server::serial_print_active() || printer_lock::locked()) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=mesh code=no_serial_job");
  } else if (!x || !y || !w || !h || !buddy::rme_mesh_area::Area { *x, *y, *w, *h }.valid(X_BED_SIZE, Y_BED_SIZE)) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=mesh code=invalid_area");
  } else {
    buddy::rme_mesh_area::pending = { *x, *y, *w, *h };
    SERIAL_ECHOLNPGM("RME_MESH accepted=1");
  }
  return true;
  #endif
}

static bool handle_remote_progress_service(const std::string_view command) {
  #if PRINTER_IS_PRUSA_MINI()
  // Keep the legacy M73/M117 path on flash-constrained MINI language builds.
  return false;
  #else
  constexpr std::string_view prefix = "@RME PROGRESS SET ";
  if (!command.starts_with(prefix)) return false;
  const auto percent = rme_protocol::unsigned_number(command, "percent");
  const auto paused = rme_protocol::unsigned_number(command, "paused");
  const auto remaining = rme_protocol::unsigned_number(command, "remaining");
  const bool unknown = rme_protocol::value(command, "remaining") == std::optional<std::string_view>("unknown");
  const auto tools_remaining = rme_protocol::unsigned_number(command, "tools_remaining");
  const auto tools_total = rme_protocol::unsigned_number(command, "tools_total");
  const auto tools_left_value = rme_protocol::value(command, "tools_remaining");
  const auto tools_total_value = rme_protocol::value(command, "tools_total");
  const bool has_tools = tools_left_value || tools_total_value;
  const bool unknown_tools = tools_left_value == std::optional<std::string_view>("unknown")
    && tools_total_value == std::optional<std::string_view>("unknown");
  const bool valid_tools = !has_tools || unknown_tools || (tools_remaining && tools_total && *tools_remaining <= *tools_total && *tools_total <= 200000);
  if (!serial_remote_control::session_active() || !marlin_server::serial_print_active()) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=progress code=no_serial_job");
  } else if (!percent || *percent > 100 || !paused || *paused > 1 || (!unknown && (!remaining || *remaining > 31536000)) || !valid_tools) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=progress code=invalid_argument");
  } else {
    SerialPrinting::set_rme_progress(*percent, unknown ? marlin_server::TIME_TO_END_INVALID : *remaining, *paused != 0);
    if (has_tools) {
      if (unknown_tools) SerialPrinting::clear_host_tool_changes();
      else SerialPrinting::set_host_tool_changes(*tools_remaining, *tools_total);
    }
    SERIAL_ECHOPGM("RME_PROGRESS accepted=1 percent="); SERIAL_ECHO(*percent);
    SERIAL_ECHOPGM(" remaining=");
    if (unknown) { SERIAL_ECHOPGM("unknown"); } else { SERIAL_ECHO(*remaining); }
    SERIAL_ECHOPGM(" paused="); SERIAL_ECHOLN(*paused);
  }
  return true;
  #endif
}

static bool handle_remote_control_service(const std::string_view command) {
  const bool chamber_command = command.starts_with("@RME TEMPERATURE ");
  if (!chamber_command && !command.starts_with("@RME CONTROL ")) return false;
  #if PRINTER_IS_PRUSA_MINI()
  SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=control code=unsupported");
  return true;
  #else
  if (!serial_remote_control::session_active() || printer_lock::locked()) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=control code=locked_or_no_session");
    return true;
  }
  const std::string_view prefix = chamber_command ? "@RME TEMPERATURE SET " : "@RME CONTROL SET ";
  const auto request = command.starts_with(prefix) ? rme_live_control::parse(command.substr(prefix.size()), chamber_command) : std::nullopt;
  if (!request) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=control code=invalid_argument");
    return true;
  }
  using rme_live_control::Kind;
  switch (request->kind) {
  case Kind::bed:
    marlin_server::set_target_bed(request->value);
    break;
  case Kind::nozzle: {
    const auto selected = PhysicalToolIndex::currently_selected_opt();
    auto index = request->tool.value_or(selected ? selected->to_raw() : 255);
    #if HAS_MMU2()
    if (PhysicalToolIndex::count == 1 && index < VirtualToolIndex::count
        && VirtualToolIndex::from_raw(index).is_enabled()) index = 0;
    #endif
    if (index >= PhysicalToolIndex::count || !PhysicalToolIndex::from_raw(index).is_enabled()
        #if RME_HAS_INDX()
        || (request->value > 0 && (!selected || selected->to_raw() != index))
        #endif
        ) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=control code=inactive_or_invalid_tool");
      return true;
    }
    const auto tool = PhysicalToolIndex::from_raw(index);
    thermalManager.setTargetHotend(request->value, tool);
    #if HAS_LOADCELL()
      buddy::extrusion_calibration::apply_print_temperature(index, request->value);
    #endif
    break;
  }
  case Kind::fan:
    #if HAS_CHAMBER_API()
      buddy::chamber().set_print_fan_override(request->value);
    #else
      thermalManager.set_print_fan_speed(request->value);
    #endif
    break;
  case Kind::dock_fan:
    #if RME_HAS_INDX()
      buddy::dock_cooldown::request_pwm(request->value);
      break;
    #else
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=control code=unsupported_dock_fan");
      return true;
    #endif
  case Kind::speed:
    feedrate_percentage = request->value;
    break;
  case Kind::flow: {
    const auto selected = VirtualToolIndex::currently_selected_opt();
    const auto index = request->tool.value_or(selected ? selected->to_raw() : 255);
    if (index >= VirtualToolIndex::count || !VirtualToolIndex::from_raw(index).is_enabled()) {
      SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=control code=invalid_tool");
      return true;
    }
    const auto tool = VirtualToolIndex::from_raw(index);
    planner.flow_percentage[tool] = request->value;
    planner.refresh_e_factor(tool);
    break;
  }
  case Kind::chamber:
    #if HAS_CHAMBER_API()
      if (request->value == 0 || buddy::chamber().capabilities().temperature_control_at_this_moment()) {
        buddy::chamber().set_target_temperature(request->value ? std::optional<buddy::Temperature>(request->value) : std::nullopt);
        break;
      }
    #endif
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=control code=unsupported_chamber");
    return true;
  }
  SERIAL_ECHOLNPGM("RME_CONTROL accepted=1");
  return true;
  #endif
}

static bool handle_remote_service_frame(const char *raw_command) {
  const char *payload = command_payload(raw_command);
  if (!rme_protocol::is_service_frame(raw_command)) return false;
  const std::string_view command { payload, strcspn(payload, "*") };
  if (handle_remote_ui_service(raw_command)
      || handle_remote_session_service(command)
      || handle_remote_lock_service(command)
      || handle_remote_theme_service(command)
      || handle_remote_light_service(command)
      || handle_remote_tune_service(command)
      || handle_remote_control_service(command)
      || handle_remote_progress_service(command)
      || handle_remote_mesh_area(command)
      || handle_remote_filament_service(command)
      || handle_remote_manufacturer_service(command)
      || handle_remote_machine_service(command)
      || handle_remote_stats_service(command)
      #if HAS_SERIAL_PRINT()
        #if HAS_TOOL_MAPPING() && HAS_SPOOL_JOIN()
      || rme_preflight::handle(command, remote_review.active())
        #else
      || rme_preflight::handle(command, false)
        #endif
      #endif
      #if HAS_TOOL_MAPPING() && HAS_SPOOL_JOIN()
      || handle_remote_review_service(command)
      #endif
      || handle_remote_toolmap_service(command)
      || handle_remote_spool_join_service(command)
      || handle_remote_dock_service(command)
      || handle_remote_indx_service(command)
      || buddy_rme_firmware_service(payload)
      || buddy_rme_file_service(payload)
      || handle_dialog_service_response(payload)) return true;
  SERIAL_ECHOLNPGM("echo:RME_ERROR unknown");
  return true;
}

extern "C" bool buddy_rme_service_frame(const char *raw_command) {
  return handle_remote_service_frame(raw_command);
}

static void report_service_queue_status() {
  const char *workflow = "printer";
  const char *phase = "none";
  const char *state = "idle";
  marlin_vars().peek_fsm_states([&](const fsm::States &states) {
    const auto top = states.get_top();
    if (!top) return;
    const uint8_t raw_phase = top->data.GetPhase();
#if RME_HAS_WASTEBIN_FILL_TRACKING()
    if (top->fsm_type == ClientFSM::WastebinEmptying) {
      workflow = "waste_bin";
      state = "active";
      switch (static_cast<PhaseWastebinEmptying>(raw_phase)) {
        case PhaseWastebinEmptying::prompt_full: phase = "full"; state = "waiting"; break;
        case PhaseWastebinEmptying::prompt_empty: phase = "empty"; state = "waiting"; break;
        case PhaseWastebinEmptying::raising_bed: phase = "raising_bed"; break;
        case PhaseWastebinEmptying::heating: phase = "heating"; break;
        case PhaseWastebinEmptying::purging: phase = "purging"; break;
        case PhaseWastebinEmptying::returning: phase = "returning"; break;
        default: phase = "parking"; break;
      }
    }
#endif
#if HAS_TOOL_MAPPING() && HAS_SPOOL_JOIN()
    if (remote_review.phase == rme_tool_review::Phase::editing && top->fsm_type == ClientFSM::PrintPreview) {
      workflow = "tool_mapping";
      phase = "review";
      state = "waiting";
    }
#endif
#if HAS_CRASH_DETECTION()
    if (top->fsm_type == ClientFSM::CrashRecovery) {
      workflow = "collision";
      phase = raw_phase == std::to_underlying(PhasesCrashRecovery::serial_collision) ? "inspection" : "recovery";
      state = raw_phase == std::to_underlying(PhasesCrashRecovery::serial_collision)
          || raw_phase == std::to_underlying(PhasesCrashRecovery::home_fail) ? "waiting" : "active";
    }
#endif
#if RME_HAS_INDX()
    switch (top->fsm_type) {
      case ClientFSM::NozzleMismatch: {
        const auto descriptor = rme_indx_workflow::nozzle_mismatch(raw_phase);
        workflow = descriptor.workflow;
        phase = descriptor.phase;
        state = descriptor.waiting_for_host ? "waiting" : "active";
        break;
      }
      case ClientFSM::DockCalibration:
        workflow = "indx_dock_calibration";
        phase = rme_indx_workflow::dock_calibration_phase(raw_phase);
        state = raw_phase == std::to_underlying(PhaseDockCalibration::calibration_failed) ? "waiting" : "active";
        break;
      case ClientFSM::NozzleCleanerCalibration:
        workflow = "indx_nozzle_cleaner_calibration";
        phase = rme_indx_workflow::nozzle_cleaner_phase(raw_phase);
        state = (raw_phase == std::to_underlying(PhaseNozzleCleanerCalibration::evaluating_x)
              || raw_phase == std::to_underlying(PhaseNozzleCleanerCalibration::evaluating_y)
              || raw_phase == std::to_underlying(PhaseNozzleCleanerCalibration::clean_nozzle)) ? "waiting" : "active";
        break;
      case ClientFSM::ToolOffsetsCalibration:
        workflow = "indx_tool_offset_calibration";
        phase = rme_indx_workflow::tool_offsets_phase(raw_phase, HAS_TOOL_OFFSET_NOZZLE_CLEANING_WIZARD(), true);
        state = raw_phase == std::to_underlying(PhaseToolOffsetsCalibration::calibration_failed) ? "waiting" : "active";
        break;
      default: break;
    }
#endif
  });
  SERIAL_ECHOPGM("RME_DIALOG workflow=");
  SERIAL_ECHO(workflow);
  SERIAL_ECHOPGM(" phase=");
  SERIAL_ECHO(phase);
  SERIAL_ECHOPGM(" state=");
  SERIAL_ECHOLN(state);
  SERIAL_ECHOPGM("RME_PROMPT ");
  bool first = true;
  marlin_vars().peek_fsm_states([&](const fsm::States &states) {
    const auto top = states.get_top();
    if (!top) {
      return;
    }
    const auto &responses = ClientResponses::get_fsm_responses(top->fsm_type, top->data.GetPhase());
    for (const Response response : responses) {
      if (response == Response::_none) continue;
      if (!first) SERIAL_CHAR(',');
      SERIAL_ECHOPGM(to_str(response));
      first = false;
    }
  });
  if (first) SERIAL_ECHOPGM("none");
  SERIAL_EOL();
}

static bool handle_dialog_service_response(const char *command) {
  const bool gcode = command_code_is(command, 'M', 876);
  const char *options = command;
  if (!gcode) {
    const char *payload = command_payload(command);
    constexpr char dialog_prefix[] = "@RME DIALOG ";
    constexpr char stuck_prefix[] = "@RME STUCK ";
    if (strncmp(payload, dialog_prefix, sizeof(dialog_prefix) - 1) == 0) options = payload + sizeof(dialog_prefix) - 1;
    else if (strncmp(payload, stuck_prefix, sizeof(stuck_prefix) - 1) == 0) options = payload + sizeof(stuck_prefix) - 1;
    else return false;
  }

  if (strncmp(options, "QUERY", 5) == 0 || (gcode && strchr(options, 'Q'))) {
    report_service_queue_status();
    return true;
  }
  if (!gcode && strncmp(options, "RESPOND ", 8) == 0) options += 8;
  #if HAS_SERIAL_PRINT()
  if (rme_preflight::owns_top()) {
    SERIAL_ECHOLNPGM("echo:RME_ERROR workflow=dialog code=use_preflight");
    return true;
  }
  #endif

  if (!gcode && *options == '\0') {
    return false;
  }

  const char *spos = strchr(options, 'S');
  auto requested_name = command_string_parameter(options, 'A');
  if (!gcode && !requested_name && !spos && *options) requested_name = std::string_view { options, strcspn(options, " *") };
  if (!spos && !requested_name) {
    return false;
  }

  long response_index = -1;
  if (spos) {
    char *end = nullptr;
    response_index = strtol(spos + 1, &end, 10);
    if (end == spos + 1 || response_index < 0) {
      SERIAL_ECHOLNPGM("echo:M876 requires a non-negative S button index");
      return true;
    }
  }

  std::optional<EncodedFSMResponse> encoded_response;
  marlin_vars().peek_fsm_states([&](const fsm::States &states) {
    const auto top = states.get_top();
    if (!top) {
      return;
    }
    const auto &responses = ClientResponses::get_fsm_responses(top->fsm_type, top->data.GetPhase());
    Response response = Response::_none;
    if (requested_name) {
      const auto match = std::find_if(responses.begin(), responses.end(), [&](const Response candidate) {
        return candidate != Response::_none && response_name_equal(*requested_name, to_str(candidate));
      });
      if (match != responses.end()) response = *match;
    } else {
      if (static_cast<size_t>(response_index) >= responses.size()) {
        return;
      }
      response = responses[response_index];
    }
    if (response == Response::_none) {
      return;
    }
    encoded_response = EncodedFSMResponse {
      .response = FSMResponseVariant::make(response),
      .fsm_and_phase = FSMAndPhase(top->fsm_type, top->data.GetPhase()),
    };
  });

  if (!encoded_response || !marlin_server::is_current_phase(encoded_response->fsm_and_phase, true)) {
    SERIAL_ECHOLNPGM("echo:M876 response ignored: no matching active dialog action");
    return true;
  }
  marlin_server::set_response(*encoded_response);
  return true;
}

#if HAS_LOADCELL()
static bool handle_stuck_filament_response(const char *command) {
  if (!command_code_is(command, 'M', 1601)) return false;

  const bool choose_continue = strchr(command, 'C');
  const bool choose_unload = strchr(command, 'U');
  const bool choose_abort = strchr(command, 'A');
  const uint8_t choices = uint8_t(choose_continue) + uint8_t(choose_unload) + uint8_t(choose_abort);
  if (!choices) return false; // Bare M1601 starts the internal recovery flow.

  if (choices != 1) {
    SERIAL_ECHOLNPGM("echo:M1601 response requires exactly one of C, U, or A");
    return true;
  }

  const bool recovery_active = marlin_vars().peek_fsm_states([](const fsm::States &states) {
    return states.is_active(ClientFSM::Load_unload)
      && states[ClientFSM::Load_unload]->GetPhase() == std::to_underlying(PhasesLoadUnload::FilamentStuck);
  });
  if (!recovery_active) {
    SERIAL_ECHOLNPGM("echo:M1601 response ignored: no stuck-filament prompt is active");
    return true;
  }

  const Response response = choose_continue ? Response::Continue
    : choose_unload                  ? Response::Unload
                                     : Response::Abort;
  marlin_server::set_response(EncodedFSMResponse {
    .response = FSMResponseVariant::make(response),
    .fsm_and_phase = PhasesLoadUnload::FilamentStuck,
  });
  return true;
}
#endif

/**
 * Get all commands waiting on the serial port and queue them.
 * Exit when the buffer is full or when no more characters are
 * left on the serial port.
 */
void GCodeQueue::get_serial_commands() {
  // FILE chunk dispatch can enter media code which services the main loop.
  // Serial draining is stateful (serial_count, comment state and the live
  // line buffer), so recursively entering this function would let the next
  // pipelined frame overwrite or execute inside the frame currently being
  // committed.  Keep USB servicing re-entrant, but serialize command parsing.
  static bool serial_drain_active = false;
  rme_protocol::ScopedDispatchGuard serial_drain_guard { serial_drain_active };
  if (!serial_drain_guard) return;

  buddy_rme_firmware_service_tick();
  #if HAS_SERIAL_PRINT()
    rme_preflight::tick();
  #endif
  #if HAS_TOOL_MAPPING() && HAS_SPOOL_JOIN()
    remote_review_tick();
  #endif

  // RME bulk frames are consumed out-of-band and never copied into the
  // MAX_CMD_SIZE G-code queue.
  static constexpr size_t rme_serial_line_size = 640;
  static char serial_line_buffer[NUM_SERIAL][rme_serial_line_size];
  enum class LineState : uint8_t { ok, too_long, comment };
  static_assert(LineState {} == LineState::ok);
  static LineState serial_line_state[NUM_SERIAL] = {};

  // If the command buffer is empty for too long,
  // send "wait" to indicate Marlin is still waiting.
  #if NO_TIMEOUTS > 0
    // #error dead code found by automatic analyses (see BFW-5461)
    static millis_t last_command_time = 0;
    const millis_t ms = millis();
    if (length == 0 && !serial_data_available() && ELAPSED(ms, last_command_time + NO_TIMEOUTS)) {
      SERIAL_ECHOLNPGM(MSG_WAIT);
      last_command_time = ms;
    }
  #endif

  /**
   * Loop while serial characters are incoming and the queue is not full
   */
  // Always drain up to the hidden recovery capacity. A blocking foreground
  // command may not have raised a pause/error FSM yet, but the host must still
  // be able to submit heat-wait cancellation, pause, abort, and service G-codes.
  // RX remains live even at full FIFO capacity. Only recovery/service frames
  // bypass execution; excess numbered job lines are explicitly not accepted.
  while (serial_data_available()) {
    for (uint8_t i = 0; i < NUM_SERIAL; ++i) {
      int c;
      if ((c = read_serial(i)) < 0) continue;

      if (buddy_rme_binary_upload_active()) {
        buddy_rme_binary_upload_byte(static_cast<uint8_t>(c));
        continue;
      }

      char serial_char = c;

      /**
       * If the character ends the line
       */
      if (serial_char == '\n' || serial_char == '\r') {
        const bool line_too_long = (serial_line_state[i] == LineState::too_long);

        // Start the next line with a clean state
        serial_line_state[i] = LineState::ok;

        // Skip empty lines and comments
        if (!serial_count[i]) { thermalManager.manage_heater(); continue; }

        serial_line_buffer[i][serial_count[i]] = 0;       // Terminate string

        // RME file commands can synchronously enter filesystem code which
        // services the main loop. serial_drain_guard prevents such a nested
        // call from reading into this live buffer, so the completed frame can
        // remain zero-copy. In particular, do not put a 640-byte snapshot on
        // the deliberately small Marlin task stack: the 6.8.x connection
        // query burst otherwise overflows it immediately.
        char *command = serial_line_buffer[i];
        while (*command == ' ') command++;
        serial_count[i] = 0;                              // Reset live buffer

        while (*command == ' ') command++;                // Skip leading spaces
        char *npos = (*command == 'N') ? command : nullptr;  // Require the N parameter to start the line
        const auto accepted_line_before = last_N;

        if (npos) {

          bool M110 = !rme_protocol::is_service_frame(command) && strstr_P(command, PSTR("M110")) != nullptr;

          if (M110) {
            char* n2pos = strchr(command + 4, 'N');
            if (n2pos) npos = n2pos;
          }

          gcode_N = strtol(npos + 1, nullptr, 10);

          // Validate the retransmitted bytes before treating an older line as
          // an already accepted command. This preserves checksum diagnostics
          // while allowing hosts to recover when the command's final `ok` was
          // lost among asynchronous status/action messages.
          char *apos = strrchr(command, '*');
          if (apos) {
            uint8_t checksum = 0;
            size_t count = apos - command;
            while (count) checksum ^= command[--count];
            if (strtol(apos + 1, nullptr, 10) != checksum)
              return gcode_line_error(PSTR(MSG_ERR_CHECKSUM_MISMATCH), i);
          }
          else
            return gcode_line_error(PSTR(MSG_ERR_NO_CHECKSUM), i);

          if (gcode_N != last_N + 1 && !M110) {
            // A host may retransmit a long-running numbered command before its
            // final ok. It is already executing, so do not flush RX or start a
            // Resend loop; acknowledge that processing is still alive instead.
            const auto executing_line = current_command_serial && length
              ? numbered_command_line(command_buffer[index_r])
              : std::nullopt;
            if (executing_line == gcode_N) {
              SERIAL_ECHO_MSG(MSG_BUSY_PROCESSING);
              continue;
            }
            // Marlin records a numbered line when it accepts it into the
            // command queue, before execution produces the corresponding ok.
            // If that ok is lost, OctoPrint legitimately resends the accepted
            // line. Acknowledge it without executing it twice or flushing RX.
            if (gcode_N <= last_N) {
              SERIAL_ECHOLNPGM(MSG_OK);
              continue;
            }
            return gcode_line_error(PSTR(MSG_ERR_LINE_NO), i);
          }

          last_N = gcode_N;
        }

        // Only this explicit safety/recovery whitelist may bypass normal FIFO
        // execution. Ordinary commands already in flight may occupy a hidden
        // receive slot, but never gain priority semantics.
        const bool priority_service = is_priority_service_command(command);

        #if DISABLED(EMERGENCY_PARSER)
          // Process critical commands early
          if (priority_service && command_code_is(command, 'M', 108)) {
            wait_for_heatup = false;
          }
          if (priority_service && command_code_is(command, 'M', 112)) kill(PSTR("Emergency stop (M112)"), nullptr, true);
          if (priority_service && command_code_is(command, 'M', 410)) quickstop_stepper();
          if (priority_service && is_print_abort_command(command)) {
            wait_for_heatup = false;
            marlin_server::print_abort();
            SERIAL_ECHOLNPGM(MSG_OK);
            continue;
          }
        #endif

        // A queued M601 would remain behind a blocking M109/M190/M191. Consume
        // serial pause immediately and release an active heater wait first.
        if (priority_service && command_code_is(command, 'M', 601)) {
          wait_for_heatup = false;
          marlin_server::print_pause(false);
          SERIAL_ECHOLNPGM(MSG_OK);
          continue;
        }

        // Resume is a priority service action only from a stable ordinary
        // pause. Recovery/error dialogs must be answered explicitly with M876
        // or their dedicated command instead of being bypassed by M602.
        if (priority_service && command_code_is(command, 'M', 602)) {
          if (marlin_server::printer_paused() && !dialog_blocks_generic_resume()) {
            marlin_server::print_resume(false);
          } else {
            SERIAL_ECHOLNPGM("echo:M602 ignored: printer is not safely resumable");
          }
          SERIAL_ECHOLNPGM(MSG_OK);
          continue;
        }

        #if HAS_LOADCELL()
          // M1601 owns the foreground G-code slot while its recovery FSM is
          // visible. Consume its C/U/A response directly from serial RX so a
          // paused host can act without waiting behind that blocking command.
          if (priority_service && handle_stuck_filament_response(command)) {
            SERIAL_ECHOLNPGM(MSG_OK);
            continue;
          }
        #endif

        // M876 S<n> selects the zero-based button from the currently visible
        // FSM dialog. Consume it directly so MMU Retry and other recovery
        // actions cannot be blocked behind the command that owns the normal
        // foreground queue.
        if (priority_service && handle_dialog_service_response(command)) {
          SERIAL_ECHOLNPGM(MSG_OK);
          continue;
        }

        // @RME frames are an out-of-band serial control protocol. They retain
        // the host's line/checksum accounting but never enter the print G-code
        // FIFO or manipulate screen objects from Marlin's serial task.
        if (line_too_long && rme_protocol::is_service_frame(command)) {
          // Never act on a partial service frame, especially preview metadata.
          SERIAL_ECHOLNPGM("echo:RME_ERROR code=frame_too_long");
          SERIAL_ECHOLNPGM(MSG_OK);
          return;
        }
        if (handle_remote_service_frame(command)) {
          SERIAL_ECHOLNPGM(MSG_OK);
          // A host may pipeline the whole connection handshake without
          // waiting for each `ok`.  Several query replies can exceed a USB
          // CDC transmit window, and producing all of them in this serial
          // reader pass starves the USB task long enough to corrupt the
          // pending response stream on xBuddy.  Return to the scheduler after
          // every complete service frame so USB can drain it before the next
          // command.  Raw binary payload bytes still use their dedicated fast
          // path above and retain the negotiated chunk/window sizes.
          return;
        }

        #if defined(NO_TIMEOUTS) && NO_TIMEOUTS > 0
          // #error dead code found by automatic analyses (see BFW-5461)
          last_command_time = ms;
        #endif

        if (buddy_sdcard_upload_active()) {
          if (is_M29(command)) {
            buddy_sdcard_upload_finish_command();
          }
          else {
            buddy_sdcard_upload_handle_line(command);
          }
          SERIAL_ECHOLNPGM(MSG_OK);
          continue;
        }

        if (command_code_is(command, 'M', 28)) {
          buddy_sdcard_upload_start_command(command);
          SERIAL_ECHOLNPGM(MSG_OK);
          continue;
        }

#if HAS_SERIAL_PRINT()
        // notify serial printing about command
        if (!SerialPrinting::serial_command_hook(command)) {
          continue;
        }
#endif

        if (length >= recovery_capacity) {
          // Preserve the accepted-line watermark and queued moves. Never let
          // a saturated/held job FIFO hide a later unnumbered M604 or query.
          if (npos) {
            last_N = accepted_line_before;
            SERIAL_ECHOPAIR("Resend:", last_N + 1);
            SERIAL_EOL();
          } else {
            SERIAL_ERROR_MSG("Command buffer full: retry command after resume");
          }
          continue;
        }
        if (line_too_long) {
          // Reported only once the cropped command is certain to run - a dialog raised
          // for a line rejected above could not be dismissed while the host resends it.
          // Echo rather than error: hosts match error text against a list of recoverable
          // conditions and abort the print on anything else.
          PORT_REDIRECT(i);
          SERIAL_ECHO_MSG(MSG_LINE_TOO_LONG);
          marlin_server::set_warning(WarningType::GcodeCropped);
        }

        // Add the command to the queue
        _enqueue(serial_line_buffer[i], true
          #if NUM_SERIAL > 1
            // #error dead code found by automatic analyses (see BFW-5461)
            , i
          #endif
        );
      }
      else if (serial_line_state[i] == LineState::comment) {
        // Drop the rest of the line, however long it grows
      }
      else if (serial_char == ';') {
        serial_line_state[i] = LineState::comment;
      }
      else if (serial_count[i] >= static_cast<int>(rme_serial_line_size - 1)
        || (serial_count[i] >= MAX_CMD_SIZE - 1
          && !rme_protocol::is_service_frame({ serial_line_buffer[i], static_cast<size_t>(serial_count[i]) }))) {
        // Keep fetching, but ignore normal characters beyond the max length
        // The cropped command will be injected when EOL is reached
        serial_line_state[i] = LineState::too_long;
      }
      else if (serial_char == '\\') {  // Handle escapes
        // if we have one more character, copy it over
        if ((c = read_serial(i)) >= 0) {
          serial_line_buffer[i][serial_count[i]++] = (char)c;
        }
      }
      else { // it's not a newline, carriage return, comment or escape char
        serial_line_buffer[i][serial_count[i]++] = serial_char;
      }
    } // for NUM_SERIAL
  } // queue has space, serial has data
}

/**
 * Add to the circular command queue the next command from:
 *  - The command-injection queue (injected_commands_P)
 *  - The active serial input (usually USB)
 *  - The SD card file being actively printed
 */
void GCodeQueue::get_available_commands() {

  // Pausing must hold execution, not RX: M602/M604 and RME recovery queries
  // are dispatched here before ordinary commands enter the bounded FIFO.
  get_serial_commands();

}

/**
 * Get the next command in the queue, optionally log it to SD, then dispatch it
 */
void GCodeQueue::advance() {

  #if HAS_CRASH_DETECTION() && HAS_SERIAL_PRINT()
    if (buddy::serial_collision::replay_one()) return;
  #endif

  // Process immediate commands
  if (process_injected_command()) {
    delay(1); // Safety measure to avoid locking async job in inject queue (buffering a file)
    return;
  }

  // Return if the G-code buffer is empty
  if (!length
    #if HAS_SERIAL_PRINT()
      || marlin_server::serial_print_fifo_held()
    #endif
  ) {
    delay(1);
    return;
  }

  #if HAS_CRASH_DETECTION() && HAS_SERIAL_PRINT()
    // Replayed commands were already acknowledged. Execute them internally,
    // ahead of the untouched host FIFO, without consuming another host line.
    if (get_current_sdpos() == SDPOS_INVALID
        && !buddy::serial_collision::prepare(command_buffer[index_r])) return;
  #endif

  last_executed_sdpos = queue.get_current_sdpos();
  current_command_serial = last_executed_sdpos == SDPOS_INVALID;
  gcode.process_next_command();
  current_command_serial = false;
  executed_commmand_count++;

  // The queue may be reset by a command handler or by code invoked by idle() within a handler
  if (length) {
    --length;
    if (++index_r >= recovery_capacity) index_r = 0;
  }

}
