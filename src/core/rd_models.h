// Riden RD60xx models, register map, decoding of register blocks and encoding of setpoints.
//
// The model comes from register 0 and selects the scaling (D3: the whole RD60xx family).
// This is the C++ twin of MODELS, GROUPS, NEVER_WRITE and decode() in tools/rdlib.py; keep the
// two in step. Everything here comes from community projects and is still to be confirmed on
// real supplies (phase 0).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace rdc {

// One model, or a family of ids that share the scaling.
struct Model {
  const char* name;   // "RD6024"
  uint16_t id_first;  // ids id_first..id_last (register 0) are this model
  uint16_t id_last;
  uint16_t v_div;     // raw units per volt (setpoints, output, battery, presets)
  uint16_t i_div;     // raw units per ampere
  uint16_t p_div;     // raw units per watt
  float v_max;        // hardware limits of the model
  float i_max;
  uint16_t v_in_div;  // raw units per volt of the input voltage (register 14)
  // Models that switch current ranges (RD6012P): the current divisor per value of register 20.
  // range_count == 0 for every other model.
  std::array<uint16_t, 2> i_div_by_range;
  uint8_t range_count;

  bool has_ranges() const { return range_count > 0; }
  // Rated output power. The table has no separate figure yet, so it is v_max * i_max
  // (1440 W for the RD6024, as in its manual).
  float p_max() const { return v_max * i_max; }
};

// The model table, in the order of rdlib.MODELS.
const Model* models();
size_t model_count();

// The model for a register-0 id, or nullptr for an unknown id. Never guesses: the caller shows
// "unknown model" with the raw values.
const Model* model_for_id(uint16_t id);
// By name, case-insensitive ("rd6024"), or nullptr.
const Model* model_by_name(const char* name);
// The id the simulator reports for a model: the first id, except 60241 for the RD6024 (the id
// seen on real units), as rd_sim does.
uint16_t sim_id(const Model& model);

// Current divisor for a range model and a value of register 20, or nullopt if the range value
// is unknown or out of the table. For other models: i_div.
std::optional<uint16_t> current_divisor(const Model& model, std::optional<uint16_t> range);

// ------------------------------------------------------------------------------------------
// Register addresses (holding registers)
// ------------------------------------------------------------------------------------------
namespace reg {
constexpr uint16_t kId = 0;
constexpr uint16_t kSerialHi = 1;
constexpr uint16_t kSerialLo = 2;
constexpr uint16_t kFirmware = 3;
constexpr uint16_t kIntTempCSign = 4;
constexpr uint16_t kIntTempC = 5;
constexpr uint16_t kIntTempFSign = 6;
constexpr uint16_t kIntTempF = 7;
constexpr uint16_t kVSet = 8;
constexpr uint16_t kISet = 9;
constexpr uint16_t kVOut = 10;
constexpr uint16_t kIOut = 11;
constexpr uint16_t kPOutHi = 12;
constexpr uint16_t kPOutLo = 13;
constexpr uint16_t kVIn = 14;
constexpr uint16_t kKeypadLock = 15;
constexpr uint16_t kProtection = 16;
constexpr uint16_t kCvCc = 17;
constexpr uint16_t kOutput = 18;
constexpr uint16_t kPreset = 19;        // write n = recall preset Mn
constexpr uint16_t kCurrentRange = 20;  // RD6012P only
constexpr uint16_t kBatteryMode = 32;
constexpr uint16_t kVBattery = 33;
constexpr uint16_t kExtTempCSign = 34;
constexpr uint16_t kExtTempC = 35;
constexpr uint16_t kExtTempFSign = 36;
constexpr uint16_t kExtTempF = 37;
constexpr uint16_t kAhHi = 38;
constexpr uint16_t kAhLo = 39;
constexpr uint16_t kWhHi = 40;
constexpr uint16_t kWhLo = 41;
constexpr uint16_t kYear = 48;  // 48..53: year, month, day, hour, minute, second
constexpr uint16_t kCalibrationFirst = 55;  // 55..62: read only, never written
constexpr uint16_t kCalibrationLast = 62;
constexpr uint16_t kTakeOk = 66;  // 66..72: settings
constexpr uint16_t kTakeOut = 67;
constexpr uint16_t kBootPower = 68;
constexpr uint16_t kBuzzer = 69;
constexpr uint16_t kLogo = 70;
constexpr uint16_t kLanguage = 71;
constexpr uint16_t kBacklight = 72;
constexpr uint16_t kPresetsFirst = 80;  // 80..119: M0..M9, 4 registers each (V, I, OVP, OCP)
constexpr uint16_t kSystem = 256;       // bootloader entry: never written
}  // namespace reg

// Registers that nothing in this project ever writes: calibration 55..62 and 256 (CLAUDE.md).
bool never_write(uint16_t reg);
// True if any register of start..start+count-1 is a never-write register.
bool touches_never_write(uint16_t start, size_t count);

// ------------------------------------------------------------------------------------------
// Register groups: the blocks a controller reads, one transaction each
// ------------------------------------------------------------------------------------------
enum class GroupId : uint8_t {
  identity,     // 0..3: model, serial, firmware
  temperature,  // 4..7: internal temperature
  status,       // 8..18 (8..20 for range models): setpoints, measurements, V in, flags, output
  battery,      // 32..41: battery mode and voltage, probe temperature, Ah, Wh
  clock,        // 48..53
  calibration,  // 55..62: read only
  settings,     // 66..72
  presets,      // 80..119: M0..M9
};
constexpr size_t kGroupCount = 8;

struct Group {
  GroupId id;
  const char* name;
  uint16_t start;
  uint16_t count;
};

// The group with its registers. For `status`, pass the model: range models read 8..20 so that
// register 20 (the current range) arrives in the same block as the currents.
Group group(GroupId id, const Model* model = nullptr);
const char* group_name(GroupId id);

// ------------------------------------------------------------------------------------------
// Decoded state
// ------------------------------------------------------------------------------------------
enum class Protection : uint8_t { none, ovp, ocp, other };  // other: a code we do not know
enum class OutputMode : uint8_t { cv, cc };

struct ClockValue {
  uint16_t year = 0;
  uint16_t month = 0, day = 0, hour = 0, minute = 0, second = 0;
};

struct SettingsValue {  // registers 66..72 as they are
  uint16_t take_ok = 0, take_out = 0, boot_power = 0, buzzer = 0, logo = 0, language = 0,
           backlight = 0;
};

struct PresetValue {  // one of M0..M9, in V and A
  float v = 0, i = 0, ovp = 0, ocp = 0;
};

// Everything known about the supply. A field without a value was never read (or could not be
// decoded); it is never 0 by default. decode_block() fills only what its block contains.
// The probe readings the supply can mean (an NTC 10 kOhm on registers 34/35). Outside: no probe
// plugged in (the RD6024 then reads -191 °C, phase 0), a broken probe or a garbled register. Such a
// value is decoded as missing, never shown or used as a temperature.
constexpr float kProbeMinC = -40.0f;
constexpr float kProbeMaxC = 125.0f;

struct SupplyState {
  // identity
  std::optional<uint16_t> model_id;
  std::optional<uint32_t> serial;
  std::optional<uint16_t> firmware_raw;  // 136 = version 1.36
  // temperatures, °C
  std::optional<float> temp_int_c;
  std::optional<float> temp_ext_c;  // the probe; missing when none is plugged in (kProbeMinC..kProbeMaxC)
  // output, in V, A, W
  std::optional<float> v_set, i_set, v_out, i_out, p_out, v_in;
  std::optional<bool> keypad_lock;
  std::optional<Protection> protection;
  std::optional<uint16_t> protection_code;  // the raw register 16
  std::optional<OutputMode> mode;            // CV or CC (as the supply reports it, also when off)
  std::optional<bool> output;
  std::optional<uint16_t> preset;            // register 19 (does not follow the front panel)
  std::optional<uint16_t> current_range;     // register 20 (RD6012P)
  // battery
  std::optional<bool> battery_mode;
  std::optional<float> v_battery;
  std::optional<float> ah, wh;
  // other groups
  std::optional<ClockValue> clock;
  std::optional<SettingsValue> settings;
  std::array<std::optional<PresetValue>, 10> presets;  // M0..M9
  std::optional<std::array<uint16_t, 8>> calibration;  // raw 55..62, read only
};

// Decodes the registers start..start+count-1 into `state`. Only values whose registers are all
// in the block are set; everything else is left as it was. Pairs (sign + value, high + low)
// must be in the same block.
//
// Without a model (nullptr: unknown id) the unscaled values are still decoded (flags, ids,
// temperatures, clock, settings, Ah/Wh); the scaled ones (V, A, W) are left empty.
// For a range model the currents need register 20: from the same block, else the value already
// in state.current_range; when neither is known, the currents are left empty rather than
// guessed.
void decode_block(const Model* model, uint16_t start, const uint16_t* regs, size_t count,
                  SupplyState& state);

// "1.36" from 136 into buf (at least 8 bytes). Returns buf.
const char* format_firmware(uint16_t raw, char* buf, size_t size);
const char* protection_name(Protection p);  // "none", "OVP", "OCP", "other"
const char* mode_name(OutputMode m);        // "CV", "CC"

// ------------------------------------------------------------------------------------------
// Encoding setpoints (SI -> raw register value)
// ------------------------------------------------------------------------------------------

// value * divisor, rounded to the nearest step. nullopt if the result is not 0..65535 or the
// value is not a number.
std::optional<uint16_t> encode_scaled(float value, uint16_t divisor);
std::optional<uint16_t> encode_voltage(const Model& model, float volts);
// For a range model the range (register 20) is needed; nullopt when it is unknown.
std::optional<uint16_t> encode_current(const Model& model, float amps,
                                       std::optional<uint16_t> range = std::nullopt);
// The six clock registers 48..53.
std::array<uint16_t, 6> clock_registers(const ClockValue& c);

}  // namespace rdc
