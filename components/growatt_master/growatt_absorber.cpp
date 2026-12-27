#include "growatt_absorber.h"
#include "growatt_master.h"
#include "growatt_inverter.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace esphome {
namespace growatt_master {

static const char *const TAG = "growatt_absorber";
static const uint8_t ABS_PREFS_VERSION = 1;
static const uint8_t ABS_SAVED_VERSION = 2;

// Must match ABSORBER_MODES in __init__.py.
static const char *const MODES[ABSORB_MODE_COUNT] = {"Off", "Monitor", "Active"};

// Output above this means the battery does not take all of the unit's sun.
static const float FEEDING_W = 50.0f;
// What PV gives above the charge rate leaves on the AC side, so the rate always
// stays this far above PV: own sun first.
static const uint8_t PV_MARGIN_PCT = 2;
// Changes smaller than this are not worth a register write.
static const uint8_t RATE_DEADBAND_PCT = 2;
// The meter shows the result of a change after about 5 s.
static const uint32_t REACT_MS = 8000;
static const uint32_t IDLE_MS = 120000;
static const uint32_t SILENT_MS = 90000;
static const uint8_t OP_TRIES = 3;
static const uint32_t OP_RETRY_MS = 60000;
static const uint32_t MONITOR_LOG_MS = 60000;
static const float SOC_HYSTERESIS = 2.0f;
// PV below this is dusk, not production.
static const float MIN_PV_W = 50.0f;

// Register groups an engaged unit differs in.
static const uint8_t OP_CHARGE_RATE = 0;
static const uint8_t OP_AC_CHARGE = 1;

static uint32_t stamp(uint32_t now) { return now == 0 ? 1 : now; }

// ------------------------------ persistence ------------------------------

void GrowattAbsorber::setup() {
  this->pref_ = global_preferences->make_preference<AbsorberPrefs>(
      fnv1_hash("growatt_absorber_settings"));
  AbsorberPrefs p{};
  if (this->pref_.load(&p) && p.version == ABS_PREFS_VERSION) {
    for (uint8_t i = 0; i < ABS_SETTING_COUNT; i++)
      if (p.written & (1u << i))
        this->values_[i] = p.values[i];
    if (p.mode < ABSORB_MODE_COUNT)
      this->mode_ = p.mode;
  }
  for (uint8_t i = 0; i < ABS_SETTING_COUNT; i++)
    if (this->nums_[i] != nullptr)
      this->nums_[i]->publish_state(this->values_[i]);
  if (this->mode_sel_ != nullptr)
    this->mode_sel_->publish_state(MODES[this->mode_]);

  uint32_t base = fnv1_hash("growatt_absorber_unit");
  this->units_.resize(this->hub_->size());
  for (size_t i = 0; i < this->units_.size(); i++) {
    AbsorbUnit &u = this->units_[i];
    u.inv = this->hub_->at(i);
    u.slot = (uint8_t) i;
    u.pref = global_preferences->make_preference<AbsorberSaved>(base + i);
    AbsorberSaved s{};
    if (u.pref.load(&s) && s.version == ABS_SAVED_VERSION && s.engaged) {
      u.saved = s;
      u.state = UNIT_RELEASING;
      // Production still fills the room it made. The first step starts from
      // the rate read back from the unit.
      u.winding_down = s.ac_charge == 0;
      u.target_rate = 100;
      ESP_LOGW(TAG, "slot %u: was charging from the grid at the last reboot, "
               "restoring its settings", (unsigned) i);
    }
  }
}

void GrowattAbsorber::save_prefs_() {
  AbsorberPrefs p{};
  p.version = ABS_PREFS_VERSION;
  p.mode = this->mode_;
  for (uint8_t i = 0; i < ABS_SETTING_COUNT; i++) {
    p.values[i] = this->values_[i];
    p.written |= 1u << i;
  }
  this->pref_.save(&p);
}

// Synced at once: the default flash write interval is a minute, and a reboot
// inside it would forget what the unit has to go back to.
void GrowattAbsorber::save_unit_(AbsorbUnit &u) {
  u.saved.version = ABS_SAVED_VERSION;
  u.pref.save(&u.saved);
  global_preferences->sync();
}

void GrowattAbsorber::set_setting(uint8_t field, float value) {
  if (field >= ABS_SETTING_COUNT)
    return;
  this->values_[field] = value;
  if (this->nums_[field] != nullptr)
    this->nums_[field]->publish_state(value);
  this->save_prefs_();
}

void GrowattAbsorber::set_mode(uint8_t mode) {
  if (mode >= ABSORB_MODE_COUNT)
    return;
  this->mode_ = mode;
  this->save_prefs_();
  if (this->mode_sel_ != nullptr)
    this->mode_sel_->publish_state(MODES[mode]);
  ESP_LOGI(TAG, "mode: %s", MODES[mode]);
  if (mode != ABSORB_ACTIVE)
    this->release_all("not active");
}

void GrowattAbsorberSelect::control(const std::string &value) {
  if (this->parent_ == nullptr)
    return;
  for (uint8_t i = 0; i < ABSORB_MODE_COUNT; i++)
    if (value == MODES[i])
      this->parent_->set_mode(i);
}

void GrowattAbsorber::dump_config() {
  ESP_LOGCONFIG(TAG, "Absorber: %s, up to %.0f W per battery below %.0f%% SOC, "
                "%.0f W at 100%%, %.0f min clear of a window's ends",
                MODES[this->mode_], this->val_(ABS_MAX_GRID_POWER),
                this->val_(ABS_MAX_SOC), this->val_(ABS_FULL_CHARGE_POWER),
                this->val_(ABS_WINDOW_MARGIN));
}

void GrowattAbsorber::status_(const char *text) {
  if (this->status_ts_ != nullptr && this->status_ts_->state != text)
    this->status_ts_->publish_state(text);
}

// -------------------------------- lookups --------------------------------

// Registers may be compared and written. Until the settings block has been
// read back, the local copies are defaults and not what the unit runs.
bool GrowattAbsorber::ready_(const AbsorbUnit &u) const {
  return u.inv->is_enabled() && u.inv->is_online() && u.inv->ident_trusted() &&
         u.inv->settings_read();
}

int GrowattAbsorber::minute_of_day_() const {
#ifdef USE_TIME
  if (this->clock_ != nullptr) {
    ESPTime t = this->clock_->now();
    if (t.is_valid())
      return t.hour * 60 + t.minute;
  }
#endif
  return -1;
}

// Whether the unit is inside one of its own battery first windows, at least
// margin minutes from either end: its clock is not ours, and the charging has
// to be wound down before the window closes.
bool GrowattAbsorber::battery_first_(const GrowattInverter *inv,
                                     int margin) const {
  static const int DAY = 24 * 60;
  int now = this->minute_of_day_();
  if (now < 0)
    return false;
  for (uint8_t p = 0; p < PERIOD_COUNT; p++) {
    if (!inv->get_window_enabled(MODE_BATTERY_FIRST, p))
      continue;
    int start = inv->get_window_part(MODE_BATTERY_FIRST, p, PART_START_HOUR) * 60 +
                inv->get_window_part(MODE_BATTERY_FIRST, p, PART_START_MIN);
    int stop = inv->get_window_part(MODE_BATTERY_FIRST, p, PART_STOP_HOUR) * 60 +
               inv->get_window_part(MODE_BATTERY_FIRST, p, PART_STOP_MIN);
    // Counted from the start, so a window across midnight needs no case.
    int length = (stop - start + DAY) % DAY;
    int into = (now - start + DAY) % DAY;
    if (into >= margin && into < length - margin)
      return true;
  }
  return false;
}

bool GrowattAbsorber::usable_(const AbsorbUnit &u, uint32_t now,
                              const char **why) const {
  GrowattInverter *inv = u.inv;
  if (inv->get_phases() >= 3 || !inv->get_has_battery() ||
      inv->caps().storage_family != STORAGE_TLXH) {
    *why = nullptr;  // not a candidate at all, nothing to report
    return false;
  }
  if (!this->ready_(u)) {
    *why = "not ready";
    return false;
  }
  if (u.state == UNIT_RELEASING) {
    *why = "being released";
    return false;
  }
  if (u.blocked_since != 0 && now - u.blocked_since < this->ms_(ABS_RETRY_TIME)) {
    *why = "did not respond, waiting";
    return false;
  }
  if (this->minute_of_day_() < 0) {
    *why = "clock not set";
    return false;
  }
  if (!this->battery_first_(inv, (int) this->val_(ABS_WINDOW_MARGIN))) {
    *why = "not in a battery first window";
    return false;
  }
  float limit = this->val_(ABS_MAX_SOC);
  float stop = inv->get_setting(SET_BF_STOP_SOC);
  if (stop > 0 && stop < limit)
    limit = stop;
  if (u.state == UNIT_IDLE)
    limit -= SOC_HYSTERESIS;
  if (std::isnan(inv->get_battery_soc()) || inv->get_battery_soc() >= limit) {
    *why = "battery full";
    return false;
  }
  // The rate cannot go higher and the unit still sends sun out.
  float out = inv->get_grid_power();
  if (u.state == UNIT_IDLE && inv->get_setting(SET_BF_CHARGE_RATE) >= 100 &&
      !std::isnan(out) && out > FEEDING_W) {
    *why = "takes no more than its own sun";
    return false;
  }
  *why = "";
  return true;
}

// Lowest state of charge first: it has the most room and the most use for it.
AbsorbUnit *GrowattAbsorber::unit_on_(uint8_t phase, uint32_t now) {
  AbsorbUnit *best = nullptr;
  for (auto &u : this->units_) {
    const char *why = nullptr;
    bool ok = this->usable_(u, now, &why);
    if (why == nullptr || u.inv->get_phase() != phase)
      continue;
    if (!ok) {
      ESP_LOGD(TAG, "  L%u: slot %u cannot absorb, %s", phase + 1, u.slot, why);
      continue;
    }
    if (u.state != UNIT_IDLE)
      continue;
    if (best == nullptr ||
        u.inv->get_battery_soc() < best->inv->get_battery_soc())
      best = &u;
  }
  return best;
}

AbsorbUnit *GrowattAbsorber::engaged_on_(uint8_t phase) const {
  AbsorbUnit *any = nullptr;
  uint32_t now = millis();
  for (auto &u : this->units_) {
    if (u.state != UNIT_ENGAGED || u.inv->get_phase() != phase)
      continue;
    if (this->can_draw_more_(u, now))
      return &u;
    any = &u;
  }
  return any;
}

float GrowattAbsorber::draw_(const AbsorbUnit &u) const {
  float g = u.inv->get_grid_power();
  return std::isnan(g) || g > 0 ? 0.0f : -g;
}

// False also when the battery already takes less than it is allowed: then its
// BMS is the limit, as it is on a cold pack, and a higher rate changes nothing.
bool GrowattAbsorber::can_draw_more_(const AbsorbUnit &u, uint32_t now) const {
  if (!u.converged || !this->ready_(u) || u.target_rate >= 100 ||
      this->draw_(u) >= this->val_(ABS_MAX_GRID_POWER))
    return false;
  float allowed = this->val_(ABS_FULL_CHARGE_POWER) * u.target_rate / 100.0f;
  float charging = u.inv->get_charge_power();
  return now - u.adjusted_at < SILENT_MS / 3 || std::isnan(charging) ||
         charging >= 0.8f * allowed;
}

// What units without a battery could still add on one phase if the grid had
// room for it. Zero when their panels are the limit rather than our setpoint.
float GrowattAbsorber::source_room_(uint8_t phase, float *total) const {
  float room = 0, sum = 0;
  for (auto &u : this->units_) {
    GrowattInverter *inv = u.inv;
    if (!inv->is_enabled() || !inv->is_online() || !inv->ident_trusted() ||
        inv->caps().has_storage)
      continue;
    if (!inv->rate_is_binding() || !inv->can_produce_more())
      continue;
    auto v = inv->voltage_headroom(this->hub_->get_setting(HUB_PHASE_V_HIGH),
                                   this->hub_->get_setting(HUB_LINE_V_HIGH));
    if (!std::isnan(v.headroom) && v.headroom < 0)
      continue;
    float h = inv->available_headroom();
    if (inv->get_phases() >= 3) {
      room += h / 3.0f;
      sum += h;
    } else if (inv->get_phase() == phase) {
      room += h;
      sum += h;
    }
  }
  if (total != nullptr)
    *total = sum;
  return room;
}

uint8_t GrowattAbsorber::rate_for_(const AbsorbUnit &u, float draw_w) const {
  float full = this->val_(ABS_FULL_CHARGE_POWER);
  float pv = u.inv->get_pv_power();
  if (std::isnan(pv) || pv < 0)
    pv = 0;
  float cap = this->val_(ABS_MAX_GRID_POWER);
  if (draw_w > cap)
    draw_w = cap;
  if (draw_w < 0)
    draw_w = 0;
  long low = (long) ceilf(pv * 100.0f / full) + PV_MARGIN_PCT;
  long r = lroundf((pv + draw_w) * 100.0f / full);
  if (r < low)
    r = low;
  return (uint8_t) (r > 100 ? 100 : r);
}

// Under battery first the output is whatever the battery leaves over, so on a
// unit that sends nothing out the setpoint has no effect. Raised anyway, probe
// by probe, it would be wide open when the grid first window starts. That has
// nothing to do with absorbing, so it applies in every mode.
bool GrowattAbsorber::holds(const GrowattInverter *inv) const {
  for (auto &u : this->units_) {
    if (u.inv != inv)
      continue;
    if (u.state != UNIT_IDLE)
      return true;
    if (!inv->get_has_battery() ||
        inv->caps().storage_family != STORAGE_TLXH || !this->ready_(u))
      return false;
    float out = inv->get_grid_power(), soc = inv->get_battery_soc();
    float stop = inv->get_setting(SET_BF_STOP_SOC);
    return !std::isnan(out) && out < FEEDING_W && !std::isnan(soc) &&
           soc < (stop > 0 ? stop : 100.0f) && this->battery_first_(inv, 0);
  }
  return false;
}

bool GrowattAbsorber::defers_export(uint8_t phase, float exported,
                                    uint32_t now) const {
  if (this->mode_ != ABSORB_ACTIVE || phase > 2 ||
      exported > this->val_(ABS_EXPORT_TOLERANCE) ||
      this->export_since_[phase] == 0 ||
      now - this->export_since_[phase] >= this->ms_(ABS_EXPORT_TIME))
    return false;
  AbsorbUnit *u = this->engaged_on_(phase);
  return u != nullptr && this->can_draw_more_(*u, now);
}

// -------------------------------- decisions --------------------------------

void GrowattAbsorber::engage_(AbsorbUnit &u, float draw_w, uint32_t now) {
  GrowattInverter *inv = u.inv;
  AbsorberSaved s{};
  s.engaged = 1;
  s.charge_rate = (uint8_t) inv->get_setting(SET_BF_CHARGE_RATE);
  s.ac_charge = inv->get_ac_charge();
  u.saved = s;
  this->save_unit_(u);

  u.state = UNIT_ENGAGED;
  u.converged = false;
  u.winding_down = false;
  u.op = -1;
  u.op_tries = 0;
  u.op_retry_at = 0;
  u.target_rate = this->rate_for_(u, draw_w);
  u.engaged_at = u.adjusted_at = u.last_need = now;
  u.silent_since = 0;
  u.blocked_since = 0;
  ESP_LOGI(TAG, "slot %u on L%u: charging from the grid, %.0f W wanted, SOC "
           "%.0f%%, charge rate %u%% -> %u%%",
           u.slot, inv->get_phase() + 1, draw_w, inv->get_battery_soc(),
           s.charge_rate, u.target_rate);
}

void GrowattAbsorber::release_(AbsorbUnit &u, const char *why, uint32_t now,
                               bool at_once) {
  if (at_once)
    u.winding_down = false;
  if (u.state != UNIT_ENGAGED)
    return;
  u.state = UNIT_RELEASING;
  u.converged = false;
  u.op = -1;
  u.op_tries = 0;
  u.op_retry_at = 0;
  u.winding_down = !at_once && u.saved.ac_charge == 0 &&
                   this->draw_(u) > this->val_(ABS_RELEASE_STEP);
  // From what it really draws: the battery may take less than the rate allows,
  // and steps above that would change nothing.
  if (u.winding_down)
    u.target_rate = std::min(u.target_rate, this->rate_for_(u, this->draw_(u)));
  ESP_LOGI(TAG, "slot %u: releasing after %u s, %s", u.slot,
           (unsigned) ((now - u.engaged_at) / 1000), why);
}

// Cutting 2.5 kW of charging at once exported 300 to 900 W for several seconds:
// the production it had made room for needs time to come down.
void GrowattAbsorber::wind_down_(AbsorbUnit &u, uint32_t now) {
  // After a reboot the target is only a guess, and AC charge may never have been
  // switched on.
  u.target_rate = std::min(u.target_rate,
                           (uint8_t) u.inv->get_setting(SET_BF_CHARGE_RATE));
  uint8_t low = this->rate_for_(u, 0);
  if (u.target_rate <= low || !u.inv->get_ac_charge() ||
      this->draw_(u) <= this->val_(ABS_RELEASE_STEP)) {
    u.winding_down = false;
    return;
  }
  // An export means the hub is still catching up with the previous step. Not
  // forever: the window may be about to close.
  uint8_t p = u.inv->get_phase();
  bool exporting = p < 3 && this->export_since_[p] != 0;
  if (now - u.adjusted_at <
      (exporting ? std::max(REACT_MS, this->ms_(ABS_STEP_INTERVAL)) : REACT_MS))
    return;
  long step = lroundf(this->val_(ABS_RELEASE_STEP) * 100.0f /
                      this->val_(ABS_FULL_CHARGE_POWER));
  long next = (long) u.target_rate - std::max(1L, step);
  u.target_rate = (uint8_t) std::max(next, (long) low);
  u.adjusted_at = now;
}

void GrowattAbsorber::release_all(const char *why, bool at_once) {
  // Whatever was pending belongs to a situation that is over.
  for (uint8_t p = 0; p < 3; p++)
    this->need_since_[p] = this->import_since_[p] = this->export_since_[p] = 0;
  for (auto &u : this->units_)
    this->release_(u, why, millis(), at_once);
}

void GrowattAbsorber::adjust_(AbsorbUnit &u, float delta_w, const char *why,
                              uint32_t now) {
  uint8_t r = this->rate_for_(u, this->draw_(u) + delta_w);
  int diff = (int) r - (int) u.target_rate;
  // A step the other way comes from a stale reading or from PV moving, and the
  // next reading settles it.
  if ((delta_w > 0 && diff < RATE_DEADBAND_PCT) ||
      (delta_w < 0 && diff > -RATE_DEADBAND_PCT))
    return;
  ESP_LOGI(TAG, "slot %u on L%u: %s, grid charging %.0f W %+.0f W -> charge rate "
           "%u%% to %u%%", u.slot, u.inv->get_phase() + 1, why, this->draw_(u),
           delta_w, u.target_rate, r);
  u.target_rate = r;
  u.adjusted_at = now;
  u.converged = false;
}

void GrowattAbsorber::run_engaged_(AbsorbUnit &u, float err, float need,
                                   uint32_t now) {
  bool want = need > 0;
  const char *why = "";
  // An offline unit cannot be written; its settings wait until it is back.
  if (!this->ready_(u))
    return;
  if (!this->usable_(u, now, &why)) {
    this->release_(u, why == nullptr ? "no longer a candidate" : why, now);
    return;
  }
  uint8_t p = u.inv->get_phase();
  bool exporting = this->export_since_[p] != 0;
  if (want || exporting)
    u.last_need = now;
  if (!u.converged)
    return;

  // Asked for more than its PV gives, and nothing comes from the grid.
  float draw = this->draw_(u);
  float pv = u.inv->get_pv_power();
  float asked = this->val_(ABS_FULL_CHARGE_POWER) * u.target_rate / 100.0f -
                (std::isnan(pv) ? 0.0f : pv);
  if (asked > 200.0f && draw < 50.0f) {
    if (u.silent_since == 0)
      u.silent_since = stamp(now);
    if (now - u.silent_since >= SILENT_MS) {
      ESP_LOGW(TAG, "slot %u: does not charge from the grid (%.0f W asked)",
               u.slot, asked);
      u.blocked_since = stamp(now);
      this->release_(u, "no response", now);
      return;
    }
  } else {
    u.silent_since = 0;
  }

  if (now - u.adjusted_at < REACT_MS)
    return;
  float idle = this->hub_->get_setting(HUB_IMPORT_THRESHOLD);
  float tol = this->val_(ABS_IMPORT_TOLERANCE);
  if (exporting) {
    this->adjust_(u, idle / 2.0f - err, "exporting", now);
    return;
  }
  // PV caught up with the charge rate, and the rest leaves on the AC side.
  uint8_t floor_rate = this->rate_for_(u, 0);
  if (floor_rate > u.target_rate) {
    this->adjust_(u, this->val_(ABS_FULL_CHARGE_POWER) * RATE_DEADBAND_PCT /
                         100.0f, "following PV", now);
    return;
  }
  if (now - u.adjusted_at < this->ms_(ABS_STEP_INTERVAL))
    return;
  if (err > tol || (this->import_since_[p] != 0 &&
                    now - this->import_since_[p] >= this->ms_(ABS_IMPORT_TIME))) {
    this->adjust_(u, idle / 2.0f - err, "importing", now);
  } else if (want && this->can_draw_more_(u, now)) {
    this->adjust_(u, need, "making room", now);
  }

  // Nothing left but the margin over PV, and nobody asked for more in a while.
  if (u.target_rate <= floor_rate + RATE_DEADBAND_PCT &&
      now - u.last_need >= IDLE_MS &&
      now - u.engaged_at >= this->ms_(ABS_MIN_RUN_TIME))
    this->release_(u, "no longer needed", now);
}

void GrowattAbsorber::plan(const float *err, uint32_t now) {
  float import_thr = this->hub_->get_setting(HUB_IMPORT_THRESHOLD);
  float export_thr = this->hub_->get_setting(HUB_EXPORT_THRESHOLD);
  for (uint8_t p = 0; p < 3; p++)
    if (std::isnan(err[p]))
      return;
  // In every mode: a unit may still be winding down after a switch to Off.
  for (uint8_t p = 0; p < 3; p++) {
    if (err[p] >= -export_thr)
      this->export_since_[p] = 0;
    else if (this->export_since_[p] == 0)
      this->export_since_[p] = stamp(now);
    if (err[p] <= import_thr)
      this->import_since_[p] = 0;
    else if (this->import_since_[p] == 0)
      this->import_since_[p] = stamp(now);
  }
  if (this->mode_ == ABSORB_OFF) {
    this->status_("off");
    return;
  }
  float tol = this->val_(ABS_IMPORT_TOLERANCE);

  bool want[3]{};       // more import is useful on this phase
  float target[3]{};    // import to aim for there
  bool to_battery[3]{}; // an export only the battery can take
  float total = 0;
  bool production = false;
  for (auto &u : this->units_) {
    float g = u.inv->get_grid_power(), pv = u.inv->get_pv_power();
    if (u.inv->is_online() && ((!std::isnan(pv) && pv >= MIN_PV_W) ||
                               (!u.inv->caps().has_storage && !std::isnan(g) &&
                                g >= MIN_PV_W)))
      production = true;
  }

  for (uint8_t p = 0; p < 3; p++) {
    float t = 0;
    float room = this->source_room_(p, &t);
    total = std::max(total, t);
    target[p] = std::min(tol, room);
    want[p] = t >= this->val_(ABS_MIN_POWER) && err[p] < target[p] / 2.0f;
    // Without a throttled source, an export only the battery can take: every
    // unit that could be cut is already at its minimum.
    if (!want[p] && production && err[p] < -std::max(export_thr, import_thr)) {
      want[p] = to_battery[p] = true;
      target[p] = std::min(tol, import_thr);
    }
  }

  // Room on one phase is worth nothing to a three phase unit while another
  // stays pinned, so either every pinned phase has a battery or none is used.
  // A battery that is engaged but at its limit counts as "cannot".
  AbsorbUnit *cand[3]{};
  bool can[3]{};
  float ceiling = INFINITY;  // the tightest phase nothing can be done about
  for (uint8_t p = 0; p < 3; p++) {
    can[p] = true;
    if (err[p] >= tol)
      continue;  // wide open as it is
    AbsorbUnit *e = this->engaged_on_(p);
    if (e != nullptr && (!e->converged || this->can_draw_more_(*e, now) ||
                         now - e->adjusted_at < REACT_MS))
      continue;
    cand[p] = this->unit_on_(p, now);
    can[p] = cand[p] != nullptr;
    if (!can[p])
      ceiling = std::min(ceiling, std::max(err[p], 0.0f));
  }
  bool covered = true;
  for (uint8_t p = 0; p < 3; p++) {
    // More room than the pinned phase has would only be imported. Without this
    // the others kept opening and closing it for as long as that phase stood
    // just above its own target.
    if (want[p] && can[p] && !to_battery[p] && target[p] > ceiling) {
      target[p] = ceiling;
      want[p] = err[p] < target[p] / 2.0f;
    }
    if (!want[p]) {
      this->need_since_[p] = 0;
      continue;
    }
    if (this->need_since_[p] == 0)
      this->need_since_[p] = stamp(now);
    if (!can[p]) {
      covered = false;
      ESP_LOGD(TAG, "  L%u at %+.0f W needs a battery and has none", p + 1,
               err[p]);
    }
  }

  ESP_LOGD(TAG, "  %.0f W curtailed; L1 %s, L2 %s, L3 %s%s", total,
           want[0] ? "short" : "ok", want[1] ? "short" : "ok",
           want[2] ? "short" : "ok", covered ? "" : "; not coverable");

  for (auto &u : this->units_) {
    if (u.state != UNIT_ENGAGED)
      continue;
    uint8_t p = u.inv->get_phase();
    this->run_engaged_(u, err[p], want[p] && covered ? target[p] - err[p] : 0.0f, now);
  }

  for (uint8_t p = 0; p < 3 && covered; p++) {
    AbsorbUnit *u = cand[p];
    if (u == nullptr || !want[p] ||
        now - this->need_since_[p] < this->ms_(ABS_CONFIRM_TIME))
      continue;
    GrowattInverter *inv = u->inv;
    float need = target[p] - err[p];
    if (this->mode_ == ABSORB_MONITOR) {
      if (this->monitor_log_[p] == 0 ||
          now - this->monitor_log_[p] >= MONITOR_LOG_MS) {
        this->monitor_log_[p] = stamp(now);
        ESP_LOGI(TAG, "monitor: L%u at %+.0f W, %.0f W curtailed -> would charge slot "
                 "%u (SOC %.0f%%) from the grid with %.0f W", p + 1, err[p], total,
                 u->slot, inv->get_battery_soc(), need);
      }
      continue;
    }
    this->engage_(*u, need, now);
  }

  char text[200];
  int n = snprintf(text, sizeof(text), "%s, %.0f W curtailed",
                   this->mode_ == ABSORB_ACTIVE ? "active" : "monitor", total);
  for (auto &u : this->units_) {
    if (u.state == UNIT_IDLE || n >= (int) sizeof(text))
      continue;
    n += snprintf(text + n, sizeof(text) - n, ", slot %u %s %.0f W at %u%%",
                  u.slot, u.state == UNIT_ENGAGED ? "draws" : "releasing",
                  this->draw_(u), u.target_rate);
  }
  if (n < (int) sizeof(text))
    snprintf(text + n, sizeof(text) - n, ", %u writes", (unsigned) this->writes_);
  this->status_(text);
}

// ---------------------------- register changes ----------------------------

bool GrowattAbsorber::matches_(const AbsorbUnit &u, uint8_t op) const {
  bool on = u.state == UNIT_ENGAGED || u.winding_down;
  if (op == OP_CHARGE_RATE)
    return (uint8_t) u.inv->get_setting(SET_BF_CHARGE_RATE) ==
           (on ? u.target_rate : u.saved.charge_rate);
  return u.inv->get_ac_charge() == (on || u.saved.ac_charge != 0);
}

// Order matters. Engaging, the charge rate is in place before anything can draw
// from the grid. Releasing, AC charge goes first, which stops the draw, and the
// high charge rate last.
int8_t GrowattAbsorber::next_op_(const AbsorbUnit &u) const {
  bool on = u.state == UNIT_ENGAGED || u.winding_down;
  uint8_t first = on ? OP_CHARGE_RATE : OP_AC_CHARGE;
  uint8_t last = on ? OP_AC_CHARGE : OP_CHARGE_RATE;
  if (!this->matches_(u, first))
    return first;
  return this->matches_(u, last) ? -1 : last;
}

bool GrowattAbsorber::issue_(AbsorbUnit &u, uint8_t op) {
  bool on = u.state == UNIT_ENGAGED || u.winding_down;
  bool ok = op == OP_CHARGE_RATE
                ? u.inv->set_setting(SET_BF_CHARGE_RATE,
                                     on ? u.target_rate : u.saved.charge_rate)
                : u.inv->set_ac_charge(on || u.saved.ac_charge != 0);
  u.inv->publish_settings();
  this->writes_++;
  return ok;
}

void GrowattAbsorber::converge_(AbsorbUnit &u, uint32_t now) {
  if (u.state == UNIT_IDLE || !this->ready_(u) || u.inv->writes_pending() > 0)
    return;
  if (u.op_retry_at != 0) {
    if ((int32_t) (now - u.op_retry_at) < 0)
      return;
    u.op_retry_at = 0;
  }

  // The local copy changes when a write is queued, not when it lands, so a
  // write that was dropped or refused has to be repeated explicitly.
  int8_t op = -1;
  if (u.op >= 0 && u.inv->write_failures() != u.op_failures) {
    op = u.op;
    if (++u.op_tries >= OP_TRIES) {
      u.op_tries = 0;
      if (u.state == UNIT_ENGAGED) {
        ESP_LOGW(TAG, "slot %u: refuses the change (step %d)", u.slot, op);
        u.blocked_since = stamp(now);
        this->release_(u, "write failed", now);
        // What the failed register holds is unknown, so it is written again
        // even though the local copy may already match.
        u.op = op;
        return;
      }
      ESP_LOGW(TAG, "slot %u: could not restore its settings (step %d), "
               "trying again in %u s", u.slot, op,
               (unsigned) (OP_RETRY_MS / 1000));
      u.op_retry_at = stamp(now + OP_RETRY_MS);
      return;
    }
  } else {
    u.op_tries = 0;
    if (u.winding_down)
      this->wind_down_(u, now);
    op = this->next_op_(u);
    if (op < 0 && u.winding_down) {
      u.op = -1;  // this step is in place, the next one is not due yet
      return;
    }
  }

  if (op < 0) {
    u.op = -1;
    if (u.converged)
      return;
    u.converged = true;
    if (u.state == UNIT_RELEASING) {
      u.state = UNIT_IDLE;
      u.saved = AbsorberSaved{};
      this->save_unit_(u);
      ESP_LOGI(TAG, "slot %u: back to its own settings", u.slot);
    } else {
      u.adjusted_at = now;
    }
    return;
  }

  u.converged = false;
  u.op = op;
  u.op_failures = u.inv->write_failures();
  if (!this->issue_(u, op))
    u.op_failures--;  // never left the queue: same as a failed write
}

void GrowattAbsorber::tick(uint32_t now) {
  for (auto &u : this->units_)
    this->converge_(u, now);
}

}  // namespace growatt_master
}  // namespace esphome
