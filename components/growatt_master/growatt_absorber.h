#pragma once

#include "esphome/core/component.h"
#include "esphome/core/preferences.h"
#include "esphome/components/number/number.h"
#include "esphome/components/select/select.h"
#include "esphome/components/text_sensor/text_sensor.h"
#ifdef USE_TIME
#include "esphome/components/time/real_time_clock.h"
#endif
#include <vector>

namespace esphome {
namespace growatt_master {

class GrowattHub;
class GrowattInverter;

// Uses the batteries of single phase TL-XH units as a sink for power that
// would otherwise be curtailed or exported.
//
// A three phase unit without a battery is held back by whichever phase has the
// least import. Charging a battery on that phase from the grid makes room
// there, and the hub's normal increase pass fills it.
//
// Works only inside a battery first window that something else has set: there
// the panels already charge the battery first, and AC charge has no effect
// anywhere else. The windows are never written here. Inside one, the only two
// things that change are AC charge and the battery first charge rate, at about
// 50 W per percent (measured on a MIN 6000TL-XH, 2026-12-26 and 27).
enum AbsorbMode : uint8_t {
  ABSORB_OFF = 0,
  ABSORB_MONITOR,  // decides and logs, writes nothing
  ABSORB_ACTIVE,
  ABSORB_MODE_COUNT,
};

// Must match ABSORBER_SETTINGS in __init__.py. Append only: the index is the
// position in flash.
enum AbsorbSetting : uint8_t {
  ABS_MAX_SOC = 0,
  ABS_MAX_GRID_POWER,    // W from the grid, per battery
  ABS_FULL_CHARGE_POWER, // W of charging at a charge rate of 100 %
  ABS_IMPORT_TOLERANCE,  // W per phase, also the room created per step
  ABS_IMPORT_TIME,       // s an import below the tolerance may last
  ABS_EXPORT_TOLERANCE,  // W per phase left to the battery instead of a cut
  ABS_EXPORT_TIME,       // s that may last
  ABS_STEP_INTERVAL,     // s between two charge rate changes
  ABS_CONFIRM_TIME,      // s a need must persist before engaging
  ABS_MIN_RUN_TIME,      // s engaged at least
  ABS_MIN_POWER,         // W of curtailed power worth engaging for
  ABS_RESERVED_11,       // was a window start hour
  ABS_RESERVED_12,       // was a window stop hour
  ABS_RETRY_TIME,        // s a unit is left alone after it did not respond
  ABS_WINDOW_MARGIN,     // min kept clear at both ends of a window
  ABS_RELEASE_STEP,      // W per step when the charging is wound down
  ABS_SETTING_COUNT,
};

static const uint8_t ABS_PREFS_SLOTS = 20;
static_assert(ABS_SETTING_COUNT <= ABS_PREFS_SLOTS, "absorber store is full");

struct AbsorberPrefs {
  uint8_t version;
  uint8_t mode;
  float values[ABS_PREFS_SLOTS];
  uint32_t written;
} __attribute__((packed));

// What a unit was set to before it was engaged. Written to flash before the
// first register is touched, so a reboot in the middle can still undo it.
struct AbsorberSaved {
  uint8_t version;
  uint8_t engaged;
  uint8_t charge_rate;
  uint8_t ac_charge;
  uint8_t reserved[12];
} __attribute__((packed));

enum AbsorbState : uint8_t {
  UNIT_IDLE = 0,
  UNIT_ENGAGED,
  UNIT_RELEASING,
};

struct AbsorbUnit {
  GrowattInverter *inv{nullptr};
  uint8_t slot{0};
  uint8_t state{UNIT_IDLE};
  bool converged{false};      // registers match what the state asks for
  uint8_t target_rate{0};     // charge rate while engaged or winding down, %
  bool winding_down{false};   // releasing, still charging from the grid
  AbsorberSaved saved{};
  ESPPreferenceObject pref;

  // the one write in flight
  int8_t op{-1};
  uint32_t op_failures{0};
  uint8_t op_tries{0};
  uint32_t op_retry_at{0};

  uint32_t engaged_at{0};
  uint32_t adjusted_at{0};
  uint32_t last_need{0};
  uint32_t silent_since{0};   // asked to draw, does not; 0 = responding
  uint32_t blocked_since{0};  // 0 = not blocked
};

class GrowattAbsorber {
 public:
  void set_parent(GrowattHub *hub) { this->hub_ = hub; }
  void setup();
  void dump_config();

  // Every hub update: carries register writes forward, one at a time.
  void tick(uint32_t now);
  // Every control step with a live meter. err: positive = import.
  void plan(const float *err, uint32_t now);
  // at_once skips winding down, for when there is no grid to charge from.
  void release_all(const char *why, bool at_once = false);

  // The hub must not move this unit's output: it is charging from the grid, or
  // its battery takes all its sun and the setpoint has nothing to act on.
  bool holds(const GrowattInverter *inv) const;
  // A small, short export the battery on that phase is already picking up.
  bool defers_export(uint8_t phase, float exported, uint32_t now) const;

#ifdef USE_TIME
  void set_clock(time::RealTimeClock *clock) { this->clock_ = clock; }
#endif
  void set_mode(uint8_t mode);
  void set_setting(uint8_t field, float value);
  void set_default(uint8_t field, float v) {
    if (field < ABS_SETTING_COUNT)
      this->values_[field] = v;
  }
  void set_setting_number(uint8_t field, number::Number *n) {
    if (field < ABS_SETTING_COUNT)
      this->nums_[field] = n;
  }
  void set_mode_select(select::Select *s) { this->mode_sel_ = s; }
  void set_status_text_sensor(text_sensor::TextSensor *ts) { this->status_ts_ = ts; }

 protected:
  float val_(uint8_t f) const { return this->values_[f]; }
  uint32_t ms_(uint8_t f) const { return (uint32_t) (this->values_[f] * 1000.0f); }
  void save_prefs_();
  void save_unit_(AbsorbUnit &u);
  bool ready_(const AbsorbUnit &u) const;
  int minute_of_day_() const;
  bool battery_first_(const GrowattInverter *inv, int margin) const;
  bool usable_(const AbsorbUnit &u, uint32_t now, const char **why) const;
  AbsorbUnit *unit_on_(uint8_t phase, uint32_t now);
  AbsorbUnit *engaged_on_(uint8_t phase) const;
  float draw_(const AbsorbUnit &u) const;
  bool can_draw_more_(const AbsorbUnit &u, uint32_t now) const;
  float source_room_(uint8_t phase, float *total) const;
  uint8_t rate_for_(const AbsorbUnit &u, float draw_w) const;

  void engage_(AbsorbUnit &u, float draw_w, uint32_t now);
  void release_(AbsorbUnit &u, const char *why, uint32_t now, bool at_once = false);
  void wind_down_(AbsorbUnit &u, uint32_t now);
  void adjust_(AbsorbUnit &u, float delta_w, const char *why, uint32_t now);
  void run_engaged_(AbsorbUnit &u, float err, float need, uint32_t now);
  void converge_(AbsorbUnit &u, uint32_t now);
  int8_t next_op_(const AbsorbUnit &u) const;
  bool matches_(const AbsorbUnit &u, uint8_t op) const;
  bool issue_(AbsorbUnit &u, uint8_t op);
  void status_(const char *text);

  GrowattHub *hub_{nullptr};
#ifdef USE_TIME
  time::RealTimeClock *clock_{nullptr};
#endif
  uint8_t mode_{ABSORB_OFF};
  float values_[ABS_SETTING_COUNT]{};
  number::Number *nums_[ABS_SETTING_COUNT]{};
  select::Select *mode_sel_{nullptr};
  text_sensor::TextSensor *status_ts_{nullptr};
  ESPPreferenceObject pref_;
  // mutable access through const lookups is limited to pointers handed out
  mutable std::vector<AbsorbUnit> units_;

  uint32_t need_since_[3]{};
  uint32_t import_since_[3]{};
  uint32_t export_since_[3]{};
  uint32_t monitor_log_[3]{};
  uint32_t writes_{0};
};

class GrowattAbsorberSelect : public select::Select {
 public:
  void set_parent(GrowattAbsorber *p) { this->parent_ = p; }

 protected:
  void control(const std::string &value) override;
  GrowattAbsorber *parent_{nullptr};
};

class GrowattAbsorberNumber : public number::Number {
 public:
  void set_parent(GrowattAbsorber *p) { this->parent_ = p; }
  void set_field(uint8_t f) { this->field_ = f; }

 protected:
  void control(float value) override {
    if (this->parent_ != nullptr)
      this->parent_->set_setting(this->field_, value);
  }
  GrowattAbsorber *parent_{nullptr};
  uint8_t field_{0};
};

}  // namespace growatt_master
}  // namespace esphome
