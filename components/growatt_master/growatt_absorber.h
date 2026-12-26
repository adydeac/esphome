#pragma once

#include "esphome/core/component.h"
#include "esphome/core/preferences.h"
#include "esphome/components/number/number.h"
#include "esphome/components/select/select.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include <vector>

namespace esphome {
namespace growatt_master {

class GrowattHub;
class GrowattInverter;

// Uses the batteries of single phase TL-XH units as a sink for power that
// would otherwise be curtailed or exported.
//
// A three phase unit without a battery is held back by whichever phase has the
// least import. Once a battery on that phase has stopped feeding the grid and
// is still charging from its own panels only, the last thing that can make room
// there is charging it from the grid. That is what this does: it creates the
// room, and the hub's normal increase pass fills it.
//
// Measured on a MIN 6000TL-XH (2026-12-26): AC charge does nothing while a grid
// first window is active, at any rate. Under battery first the charge rate
// limits PV and grid charging together, linearly, at about 50 W per percent,
// and the unit follows a change within 5 s. So engaging a unit means swapping
// its windows, and the charge rate is the actuator.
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
  ABS_WINDOW_START,      // h, battery first window while engaged
  ABS_WINDOW_STOP,       // h
  ABS_RETRY_TIME,        // s a unit is left alone after it did not respond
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
  uint16_t windows;     // bit mode * PERIOD_COUNT + period: enabled
  uint8_t window[4];    // battery first period 1, by WindowPart
  uint8_t reserved[6];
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
  uint8_t target_rate{0};     // charge rate while engaged, %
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
  uint32_t held_since{0};     // output kept down until this ages out; 0 = no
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
  void release_all(const char *why);

  // The hub must not raise this unit's output.
  bool holds(const GrowattInverter *inv) const;
  // A small, short export the battery on that phase is already picking up.
  bool defers_export(uint8_t phase, float exported, uint32_t now) const;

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
  bool usable_(const AbsorbUnit &u, uint32_t now, const char **why) const;
  AbsorbUnit *unit_on_(uint8_t phase, uint32_t now);
  AbsorbUnit *engaged_on_(uint8_t phase) const;
  float draw_(const AbsorbUnit &u) const;
  bool can_draw_more_(const AbsorbUnit &u, uint32_t now) const;
  float source_room_(uint8_t phase, float *total) const;
  uint8_t rate_for_(const AbsorbUnit &u, float draw_w) const;

  void engage_(AbsorbUnit &u, float draw_w, uint32_t now);
  void release_(AbsorbUnit &u, const char *why, uint32_t now);
  void adjust_(AbsorbUnit &u, float delta_w, const char *why, uint32_t now);
  void run_engaged_(AbsorbUnit &u, float err, float need, uint32_t now);
  void converge_(AbsorbUnit &u, uint32_t now);
  int8_t next_op_(const AbsorbUnit &u) const;
  bool matches_(const AbsorbUnit &u, uint8_t op) const;
  bool issue_(AbsorbUnit &u, uint8_t op);
  void status_(const char *text);

  GrowattHub *hub_{nullptr};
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
