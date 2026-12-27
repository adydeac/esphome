#include "growatt_master.h"
#include "growatt_inverter.h"
#include "growatt_absorber.h"
#include "growatt_meter.h"
#include "esphome/core/log.h"
#include "esphome/core/hal.h"
#include <cmath>
#include <cstring>
#include <cstdarg>

namespace esphome {
namespace growatt_master {

static const char *const TAG = "growatt_master";

// Must match OFFLINE_ACTIONS in __init__.py.
static const char *const OFFLINE_ACTIONS[OFF_ACTION_COUNT] = {
    "Stop", "Hold", "Hold then reduce"};


static const char *health_text(uint8_t h) {
  switch (h) {
    case METER_ONLINE: return "online";
    case METER_STALLED: return "stalled";
    default: return "offline";
  }
}

void GrowattHub::setup() {
  uint32_t hash = fnv1_hash("growatt_hub_settings");
  this->pref_ = global_preferences->make_preference<GrowattHubPrefs>(hash);


  // set_default() has already filled values_ with what the YAML asked for.
  // Anything the store does not carry has to keep it, so the defaults are held
  // aside for the legacy test below rather than being overwritten in place.
  float configured[HUB_SETTING_COUNT];
  for (uint8_t i = 0; i < HUB_SETTING_COUNT; i++)
    configured[i] = this->values_[i];

  GrowattHubPrefs p{};
  if (this->pref_.load(&p)) {
    if (p.version == PREFS_VERSION) {
      // A store written before the mask existed carries no record of what it
      // knew. Everything that firmware knew, it wrote, so a stored zero is
      // either a deliberate zero or a slot that did not exist yet - and the
      // configured default is the only thing that can tell the two apart. A
      // setting whose default is itself zero reads the same either way, which
      // is why this is a one boot heuristic and the mask is the real fix.
      bool legacy = p.written == 0;
      uint8_t defaulted = 0;
      for (uint8_t i = 0; i < HUB_SETTING_COUNT; i++) {
        bool stored = legacy ? !(p.values[i] == 0.0f && configured[i] != 0.0f)
                             : (p.written & (1u << i)) != 0;
        if (stored)
          this->values_[i] = p.values[i];
        else
          defaulted++;  // values_[i] still holds the configured default
      }
      if (p.offline_action < OFF_ACTION_COUNT)
        this->offline_action_ = p.offline_action;
      if (defaulted == 0)
        ESP_LOGI(TAG, "restored settings from flash");
      else
        ESP_LOGI(TAG,
                 "restored settings from flash, %u not in the store kept at "
                 "their configured default",
                 defaulted);
    } else {
      // Same size, different meaning. Falling back to the configured defaults
      // is the only safe reading of that.
      ESP_LOGW(TAG, "stored settings are version %u, expected %u - using defaults",
               p.version, PREFS_VERSION);
    }
  }
  // The inverter voltage margin took over the slot of the protection margin,
  // which was a percentage (10 by default). No volt margin is that large.
  if (this->values_[HUB_INVERTER_V_MARGIN] > INVERTER_V_MARGIN_MAX) {
    ESP_LOGW(TAG, "stored inverter margin %.1f is the old percentage, using %.1f V",
             this->values_[HUB_INVERTER_V_MARGIN], configured[HUB_INVERTER_V_MARGIN]);
    this->values_[HUB_INVERTER_V_MARGIN] = configured[HUB_INVERTER_V_MARGIN];
  }
  for (uint8_t i = 0; i < HUB_SETTING_COUNT; i++)
    this->apply_setting_(i);
  this->publish_settings_();
  if (this->offline_select_ != nullptr)
    this->offline_select_->publish_state(OFFLINE_ACTIONS[this->offline_action_]);

  // The inverters use the same idea of stalled and offline as the meter does.
  // Not because they share a bus - they may not - but because it is the same
  // question, and a second set of timeouts would be two things to tune.
  for (auto *inv : this->inverters_) {
    inv->set_health_timeouts(this->stalled_ms_, this->offline_ms_);
    inv->set_offline_probe_interval(this->offline_probe_ms_);
    inv->set_startup_grace(this->startup_grace_ms_);
    inv->set_settle_time(this->settle_ms_);
  }
  for (auto *m : this->meters_)
    m->set_health_timeouts(this->stalled_ms_, this->offline_ms_);

  // Both timers start now rather than at zero, which would make them due on the
  // first tick. The first tick is the worst moment either could fire: nothing
  // has been identified, the meter has no reading yet, and a modbus_tcp
  // transport may still be completing its connect. Deferring them by one
  // interval costs one control step and buys the identification pass an
  // uncontended bus.
  this->last_step_ = this->last_refresh_ = millis();

  if (this->absorber_ != nullptr)
    this->absorber_->setup();
}

void GrowattHub::save_prefs_() {
  GrowattHubPrefs p{};
  p.version = PREFS_VERSION;
  p.offline_action = this->offline_action_;
  for (uint8_t i = 0; i < HUB_SETTING_COUNT; i++)
    p.values[i] = this->values_[i];
  // Every field this firmware knows is written, so the mask is all of them. It
  // says nothing to this build and everything to the next one, which will read
  // this store with a longer enum.
  p.written = HUB_SETTING_COUNT == 32 ? ~0u : (1u << HUB_SETTING_COUNT) - 1u;
  this->pref_.save(&p);
}

// The thresholds are read straight out of values_ where they are used, but the
// tunables below are held in members that the control code reads on every pass,
// so a change has to be pushed into them. Doing it here rather than at each use
// keeps the hot path free of lookups.
void GrowattHub::apply_setting_(uint8_t field) {
  float v = this->values_[field];
  switch (field) {
    case HUB_UPDATE_INTERVAL: {
      uint32_t ms = (uint32_t) (v * 1000.0f);
      if (ms >= 100 && ms != this->get_update_interval()) {
        // A PollingComponent will not pick up a new interval on its own.
        this->stop_poller();
        this->set_update_interval(ms);
        this->start_poller();
        ESP_LOGI(TAG, "hub tick now %u ms", (unsigned) ms);
      }
      break;
    }
    case HUB_STEP_INTERVAL:     this->step_interval_ = (uint32_t) (v * 1000.0f); break;
    case HUB_REFRESH_INTERVAL:  this->refresh_interval_ = (uint32_t) (v * 1000.0f); break;
    case HUB_AVERAGE_SAMPLES:   this->set_avg_window((uint8_t) lroundf(v)); break;
    case HUB_STALLED_TIMEOUT:   this->stalled_ms_ = (uint32_t) (v * 1000.0f); break;
    case HUB_OFFLINE_TIMEOUT:   this->offline_ms_ = (uint32_t) (v * 1000.0f); break;
    case HUB_OFFLINE_PROBE:     this->offline_probe_ms_ = (uint32_t) (v * 1000.0f); break;
    case HUB_IMPORT_THRESHOLD:  this->import_threshold_ = v; break;
    case HUB_EXPORT_THRESHOLD:  this->export_threshold_ = v; break;
    case HUB_INCREASE_GAIN:     this->increase_gain_ = v; break;
    case HUB_DECREASE_GAIN:     this->decrease_gain_ = v; break;
    case HUB_MIN_STEP:          this->min_step_ = v; break;
    case HUB_MAX_STEP:          this->max_step_ = v; break;
    case HUB_OFFGRID_RATE:      this->offgrid_rate_ = v; break;
    case HUB_INVERTER_V_MARGIN: this->inverter_v_margin_ = v; break;
    case HUB_RESTART_DELAY:     this->restart_delay_s_ = (uint16_t) lroundf(v); break;
    case HUB_VOLTAGE_SOFT_MARGIN: this->voltage_soft_margin_ = v; break;
    case HUB_SETTLE_TIME:       this->settle_ms_ = (uint32_t) (v * 1000.0f); break;
    case HUB_STARTUP_GRACE:     this->startup_grace_ms_ = (uint32_t) (v * 1000.0f); break;
    case HUB_CAPABILITY_RATIO:
    case HUB_CAPABILITY_WINDOW:
      for (auto *inv : this->inverters_)
        inv->set_capability_params(
            this->values_[HUB_CAPABILITY_RATIO],
            (uint32_t) (this->values_[HUB_CAPABILITY_WINDOW] * 1000.0f));
      break;
    default: return;  // a plain threshold, read from values_ where it is used
  }
  // The health timeouts, the protection margin and the settle time are pushed
  // down to the inverters, which hold their own copies.
  if (field == HUB_STALLED_TIMEOUT || field == HUB_OFFLINE_TIMEOUT ||
      field == HUB_OFFLINE_PROBE || field == HUB_STARTUP_GRACE ||
      field == HUB_SETTLE_TIME) {
    for (auto *m : this->meters_)
      m->set_health_timeouts(this->stalled_ms_, this->offline_ms_);
    for (auto *inv : this->inverters_) {
      inv->set_health_timeouts(this->stalled_ms_, this->offline_ms_);
      inv->set_offline_probe_interval(this->offline_probe_ms_);
      inv->set_startup_grace(this->startup_grace_ms_);
      inv->set_settle_time(this->settle_ms_);
    }
  }
}

void GrowattHub::set_setting(uint8_t field, float value) {
  if (field >= HUB_SETTING_COUNT)
    return;
  this->values_[field] = value;
  this->apply_setting_(field);
  this->save_prefs_();
}

void GrowattHub::publish_settings_() {
  for (uint8_t i = 0; i < HUB_SETTING_COUNT; i++) {
    if (this->setting_num_[i] != nullptr)
      this->setting_num_[i]->publish_state(this->values_[i]);
  }
}

// ========================= GrowattAddressTool =========================

// Silence is the only evidence an address is free, and a single missed frame
// would fake it, so the probe is repeated before the address is declared empty.
static const uint32_t ADDR_TIMEOUT_MS = 1000;
static const uint8_t ADDR_PROBE_TRIES = 3;

void GrowattAddressTool::start() {
  if (this->step_ != ADDR_IDLE) {
    ESP_LOGW(TAG, "%s address change: already running", this->label_);
    return;
  }
  // Both default to 0, which is the Modbus broadcast address and therefore
  // never a real device. An unset field means the button was pressed by
  // accident, so nothing happens at all.
  if (this->from_ == 0 || this->to_ == 0) {
    ESP_LOGW(TAG, "%s address change: 'from' and 'to' must both be set, ignoring",
             this->label_);
    return;
  }
  if (this->from_ == this->to_) {
    ESP_LOGW(TAG, "%s address change: %u to itself, ignoring", this->label_,
             this->to_);
    return;
  }

  ESP_LOGI(TAG, "%s address change: checking whether %u is free...", this->label_,
           this->to_);
  if (this->status_ != nullptr)
    this->status_->publish_state("CHECKING");
  this->step_ = ADDR_PROBE;
  this->tries_ = 0;
  this->waiting_ = false;
}

void GrowattAddressTool::send_() {
  bool queued;
  if (this->step_ == ADDR_PROBE) {
    // Function 3 at register 0 is about the most universal question there is:
    // a device that implements it answers with data, one that does not answers
    // with an exception. Either way it has revealed itself, which is all the
    // probe needs to know. Two registers rather than one, because Eastron
    // rejects any request for an odd number and Growatt does not mind.
    this->address_ = this->to_;
    queued = this->read_holding_registers(0, 2);
  } else {
    this->address_ = this->from_;
    if (this->float_format_) {
      // Eastron keeps the address as a float32 across two registers and only
      // accepts function 16. Big endian across the pair: high word first.
      float v = (float) this->to_;
      uint32_t bits;
      memcpy(&bits, &v, sizeof(bits));
      const uint16_t values[2] = {(uint16_t) (bits >> 16), (uint16_t) bits};
      queued = this->write_multiple_registers(this->addr_reg_, values);
    } else {
      queued = this->write_single_register(this->addr_reg_, this->to_);
    }
  }
  // A refused request never produces a callback of any kind, so waiting for one
  // would burn the full timeout. The queue is empty by the time we get here
  // (loop() gates on ready_for_immediate_send()), which makes this close to
  // unreachable - but a silent stall is exactly the failure that is hard to
  // diagnose from a log, so it is handled rather than assumed away.
  if (!queued) {
    ESP_LOGW(TAG, "%s address change: request refused by the bus, retrying",
             this->label_);
    this->waiting_ = false;
    return;
  }
  this->sent_ = millis();
  this->waiting_ = true;
}

void GrowattAddressTool::answered_(bool ok_write) {
  if (this->step_ == ADDR_IDLE || !this->waiting_)
    return;
  this->waiting_ = false;
  if (this->step_ == ADDR_PROBE) {
    this->finish_("NEW ADDRESS IS IN USE", false);
    return;
  }
  this->finish_(ok_write ? "OK" : "FAILED", ok_write);
}

void GrowattAddressTool::finish_(const char *status, bool ok) {
  if (ok)
    ESP_LOGI(TAG, "%s address change: %s", this->label_, status);
  else
    ESP_LOGE(TAG, "%s address change: %s", this->label_, status);
  if (this->status_ != nullptr)
    this->status_->publish_state(status);
  this->step_ = ADDR_IDLE;
  this->waiting_ = false;
  // Drop anything of ours still queued: a probe retry that has not gone out yet
  // would otherwise fire after the tool has already reported its verdict.
  // Silent by design - clear_tx_queue_for_device() discards without callbacks,
  // so no stale answer can walk back into the state machine we just reset.
  this->clear_tx_queue_for_device();
  this->address_ = 0;  // stop matching anything on the bus
}

void GrowattAddressTool::loop() {
  if (this->step_ == ADDR_IDLE)
    return;

  if (this->waiting_) {
    if (millis() - this->sent_ < ADDR_TIMEOUT_MS)
      return;
    this->waiting_ = false;

    if (this->step_ == ADDR_PROBE) {
      if (++this->tries_ < ADDR_PROBE_TRIES) {
        ESP_LOGD(TAG, "%s address change: no answer at %u (%u/%u)", this->label_,
                 this->to_, this->tries_, ADDR_PROBE_TRIES);
        return;  // sent again below on the next pass
      }
      ESP_LOGI(TAG, "%s address change: %u is free, writing %u -> %u",
               this->label_, this->to_, this->from_, this->to_);
      this->step_ = ADDR_WRITE;
      return;
    }

    // No echo for the write. It may genuinely have failed, or the unit may have
    // adopted the new address before replying, in which case the answer came
    // from an address we were not listening on. Reported as FAILED because that
    // is what we can prove, but check the new address before assuming the worst.
    uint8_t from = this->from_, to = this->to_;
    const char *label = this->label_;
    this->finish_("FAILED", false);
    ESP_LOGW(TAG,
             "%s address change: no echo from %u. The write may still have "
             "taken effect - a unit that switches before replying answers from "
             "%u, which we were not listening on. Check both addresses.",
             label, from, to);
    return;
  }

  if (!this->ready_for_immediate_send())
    return;
  this->send_();
}

void GrowattAddressTool::on_read_registers(modbus::EntityType entity_type,
                                           uint16_t start_address,
                                           std::span<const uint16_t> registers,
                                           modbus::ResponseStatus status) {
  if (this->step_ == ADDR_IDLE || !this->waiting_)
    return;
  // An exception is still an answer, and an answer means something is there.
  if (!modbus::succeeded(status) && this->step_ == ADDR_PROBE) {
    ESP_LOGI(TAG, "%s address change: exception %u from %u - the address is taken",
             this->label_, (unsigned) static_cast<uint8_t>(status.value()),
             this->to_);
  }
  this->answered_(false);
}

void GrowattAddressTool::on_write_single_register(uint16_t address,
                                                  uint16_t value,
                                                  modbus::ResponseStatus status) {
  if (this->step_ == ADDR_IDLE || !this->waiting_)
    return;
  if (!modbus::succeeded(status)) {
    ESP_LOGE(TAG, "%s address change: exception %u on function 0x%02X",
             this->label_, (unsigned) static_cast<uint8_t>(status.value()),
             CMD_WRITE_SINGLE);
  }
  this->answered_(modbus::succeeded(status));
}

void GrowattAddressTool::on_write_multiple_registers(
    uint16_t start_address, std::span<const uint16_t> registers,
    modbus::ResponseStatus status) {
  if (this->step_ == ADDR_IDLE || !this->waiting_)
    return;
  if (!modbus::succeeded(status)) {
    ESP_LOGE(TAG, "%s address change: exception %u on function 0x%02X",
             this->label_, (unsigned) static_cast<uint8_t>(status.value()),
             CMD_WRITE_MULTI);
  }
  this->answered_(modbus::succeeded(status));
}

// A reply that does not conform to the standard shape still proves a device is
// there, which is the whole question the probe is asking. For a write it proves
// nothing about whether the register took the value, so it counts as a failure -
// which matches what the timeout would have reported anyway.
void GrowattAddressTool::on_custom_response(std::span<const uint8_t> request_pdu,
                                            std::span<const uint8_t> response_pdu,
                                            modbus::ResponseStatus status) {
  if (this->step_ == ADDR_IDLE || !this->waiting_)
    return;
  ESP_LOGD(TAG, "%s address change: non-standard reply (%u bytes)", this->label_,
           (unsigned) response_pdu.size());
  this->answered_(false);
}

// ============================== GrowattHub ==============================

void GrowattHub::set_offline_action(uint8_t a) {
  if (a >= OFF_ACTION_COUNT)
    return;
  this->offline_action_ = a;
  this->save_prefs_();
  if (this->offline_select_ != nullptr)
    this->offline_select_->publish_state(OFFLINE_ACTIONS[a]);
  ESP_LOGI(TAG, "meter offline action: %s", OFFLINE_ACTIONS[a]);
}

void GrowattOfflineActionSelect::control(const std::string &value) {
  this->publish_state(value);
  if (this->parent_ == nullptr)
    return;
  for (uint8_t i = 0; i < OFF_ACTION_COUNT; i++) {
    if (value == OFFLINE_ACTIONS[i]) {
      this->parent_->set_offline_action(i);
      return;
    }
  }
}

bool GrowattHub::grid_available() const {
  // No contactor sensor declared means we have no way of telling, and assuming
  // the mains is present is the non-intrusive default.
  if (this->grid_power_bs_ == nullptr)
    return true;
  return this->grid_power_bs_->state;
}

// The first meter is the grid reference: it is what the voltage limit and the
// import/export figures are taken from.
void GrowattHub::update_meter_health_() {
  uint8_t h = METER_OFFLINE;
  this->meter_age_ms_ = 0;
  if (!this->meters_.empty()) {
    GrowattMeter *m = this->meters_[0];
    if (m->is_enabled() && m->get_last_update() != 0) {
      this->meter_age_ms_ = (micros() - m->get_last_update()) / 1000;
      if (this->meter_age_ms_ < this->stalled_ms_)
        h = METER_ONLINE;
      else if (this->meter_age_ms_ < this->offline_ms_)
        h = METER_STALLED;
    }
  }
  if (h != this->health_) {
    ESP_LOGW(TAG, "meter is %s (last frame %u ms ago)", health_text(h),
             (unsigned) this->meter_age_ms_);
    this->health_ = h;
    if (this->state_ts_ != nullptr)
      this->state_ts_->publish_state(health_text(h));
  }
}

void GrowattHub::update_fleet_totals_() {
  float rated = 0, capacity = 0, capability = 0, power = 0;
  for (GrowattInverter *inv : this->inverters_) {
    rated += inv->rated_capacity();
    capacity += inv->installed_capacity();
    capability += inv->effective_capability();
    power += inv->contributed_power();
  }
  if (this->installed_capacity_sens_ != nullptr)
    this->installed_capacity_sens_->publish_state(rated);
  if (this->total_capacity_sens_ != nullptr)
    this->total_capacity_sens_->publish_state(capacity);
  if (this->total_capability_sens_ != nullptr)
    this->total_capability_sens_->publish_state(capability);
  if (this->total_power_sens_ != nullptr)
    this->total_power_sens_->publish_state(power);
}

void GrowattHub::update_aggregates_() {
  // The fleet totals come from the inverters alone, so they are published even
  // when the meter is missing or offline - losing the meter stops the control
  // loop, but production carries on and is still worth reporting.
  this->update_fleet_totals_();

  if (this->meters_.empty() || this->health_ == METER_OFFLINE) {
    this->import_w_ = NAN;
    this->export_w_ = NAN;
    return;
  }
  GrowattMeter *m = this->meters_[0];

  float imp = 0, exp = 0;
  bool any = false;
  for (uint8_t i = 0; i < 3; i++) {
    float p = m->get_phase_power(i);
    if (std::isnan(p))
      continue;
    any = true;
    if (p > 0)
      imp += p;
    else
      exp += -p;
  }
  if (!any) {
    this->import_w_ = NAN;
    this->export_w_ = NAN;
    return;
  }

  this->import_w_ = imp;
  this->export_w_ = exp;
  if (this->import_sens_ != nullptr)
    this->import_sens_->publish_state(imp);
  if (this->export_sens_ != nullptr)
    this->export_sens_->publish_state(exp);

  this->import_buf_[this->avg_pos_] = imp;
  this->export_buf_[this->avg_pos_] = exp;
  this->avg_pos_ = (this->avg_pos_ + 1) % this->avg_window_;
  if (this->avg_count_ < this->avg_window_)
    this->avg_count_++;

  float ai = 0, ae = 0;
  for (uint8_t i = 0; i < this->avg_count_; i++) {
    ai += this->import_buf_[i];
    ae += this->export_buf_[i];
  }
  if (this->import_avg_sens_ != nullptr)
    this->import_avg_sens_->publish_state(ai / this->avg_count_);
  if (this->export_avg_sens_ != nullptr)
    this->export_avg_sens_->publish_state(ae / this->avg_count_);
}

void GrowattHub::update_conditions_() {
  if (this->bs_grid_ != nullptr)
    this->bs_grid_->publish_state(this->grid_available());

  // Grid voltage is judged from the reference meter rather than from each
  // inverter: the readings differ by a few volts between units and the meter
  // is the one consistent source.
  bool over = false, under = false;
  if (!this->meters_.empty() && this->health_ != METER_OFFLINE) {
    GrowattMeter *m = this->meters_[0];
    for (uint8_t i = 0; i < 3; i++) {
      float v = m->get_phase_voltage(i);
      if (std::isnan(v) || v < 1.0f)
        continue;  // phase not connected
      if (v > this->values_[HUB_PHASE_V_HIGH])
        over = true;
      if (v < this->values_[HUB_PHASE_V_LOW])
        under = true;
    }
  }
  if (this->bs_over_v_ != nullptr)
    this->bs_over_v_->publish_state(over);
  if (this->bs_under_v_ != nullptr)
    this->bs_under_v_->publish_state(under);

  bool ups = false, ups_avg = false, soc_lo = false, soc_hi = false;
  for (auto *inv : this->inverters_) {
    if (!inv->is_enabled() || !inv->is_online())
      continue;
    float l = inv->get_ups_load();
    if (!std::isnan(l) && l > this->values_[HUB_UPS_MAX_LOAD])
      ups = true;
    float la = inv->get_ups_load_avg();
    if (!std::isnan(la) && la > this->values_[HUB_UPS_MAX_LOAD_AVG])
      ups_avg = true;
    float soc = inv->get_battery_soc();
    if (!std::isnan(soc)) {
      if (soc < this->values_[HUB_BATTERY_SOC_MIN])
        soc_lo = true;
      if (soc >= this->values_[HUB_BATTERY_SOC_MAX])
        soc_hi = true;
    }
  }
  if (this->bs_ups_ != nullptr)
    this->bs_ups_->publish_state(ups);
  if (this->bs_ups_avg_ != nullptr)
    this->bs_ups_avg_->publish_state(ups_avg);
  if (this->bs_soc_lo_ != nullptr)
    this->bs_soc_lo_->publish_state(soc_lo);
  if (this->bs_soc_hi_ != nullptr)
    this->bs_soc_hi_->publish_state(soc_hi);
}

// ============================== power controller ==============================

// Home Assistant records every state change and these summaries carry voltages
// to a decimal, so they move on nearly every cycle regardless. Filtering the
// identical republish here rather than at each call site keeps the call sites
// readable and costs one string compare.
void GrowattHub::publish_text_(text_sensor::TextSensor *ts, const char *s) {
  if (ts == nullptr || ts->state == s)
    return;
  ts->publish_state(s);
}

// One decision, formatted once and used twice: the log keeps the wording it had
// and the text sensor gets that same sentence instead of a category name.
//
// This is the last action taken, deliberately not the current state.
// controller_state already answers "what is the controller doing now" and will
// sit on "balanced" for hours; this answers "what did it last actually change",
// which is the question being asked when something looks wrong. The two are
// meant to be readable together, including when they disagree.
// The warn flag keeps each site at the level it had. A protection cut is a
// warning and a routine step is not, and that distinction is what makes the log
// filterable; folding both into one level to save an argument would lose it.
void GrowattHub::set_decision_(bool warn, const char *fmt, ...) {
  char buf[224];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (warn)
    ESP_LOGW(TAG, "%s", buf);
  else
    ESP_LOGI(TAG, "%s", buf);
  this->publish_text_(this->decision_ts_, buf);
}

void GrowattHub::set_ctrl_state_(const char *s) {
  if (this->ctrl_state_ == s)
    return;
  this->ctrl_state_ = s;
  ESP_LOGI(TAG, "controller: %s", s);
  if (this->ctrl_ts_ != nullptr)
    this->ctrl_ts_->publish_state(s);
}

void GrowattHub::set_all_(float pct, const char *reason) {
  // Offline units included: "stop production" has to reach a unit that is not
  // answering more than it has to reach one that is.
  for (auto *inv : this->inverters_) {
    if (inv->is_enabled())
      inv->apply_power_rate(pct);
  }
  this->set_ctrl_state_(reason);
}

// The inverter may expect to hear from us regularly, so the current setpoint is
// rewritten periodically even when it has not changed. With holding 2 cleared
// these writes stay out of the EEPROM.
// Deliberately unconditional: not "if it changed", and not "if it is online".
//
// A write that is queued and never acknowledged is dropped after its retries,
// but power_percent_ was already updated when it was queued - so the controller
// believes a setpoint is in force that the inverter never received, and nothing
// in the normal flow ever revisits it. An inverter that dropped off the bus
// while producing is the same problem seen from the other side: it keeps
// running at whatever it last heard, which is not necessarily what we think.
//
// Rewriting everything on a timer is the cheap fix. It costs one small write
// per inverter per refresh interval, and on a unit that really is gone it costs
// the write's retries in bus time before being dropped, which is the price of
// not silently diverging.
// The one case the argument above does not cover is a slot that has never been
// told anything at all. Before identification completes there is no setpoint in
// force to diverge from, so there is nothing to reassert - and identification
// re-applies the rate itself the moment it finishes, which is the same write
// arriving at a better time. Issuing it here only takes bus time away from the
// identification it is racing, and on a transport that is still connecting it
// takes it away for the full retry budget before being dropped.
void GrowattHub::refresh_all_() {
  for (auto *inv : this->inverters_) {
    if (!inv->is_enabled() || !inv->ident_done())
      continue;
    inv->apply_power_rate(inv->get_power_percent());
  }
}

// Every caller of this is a pass that adds output or moves it between phases:
// the increase pass, the three phase takers accounting and the rebalance trade.
// All of them plan against phase count, wiring and nameplate, so an
// identification that came back incomplete disqualifies a slot here - its
// capabilities are defaults, and a three phase unit read as single phase on L1
// is planned against as one.
//
// Reductions deliberately do not go through this. They run on enabled and
// online alone, because cutting output is safe whatever the model says, and
// the moment the model is unreliable is the moment that matters most.
bool GrowattHub::controllable_(GrowattInverter *inv) {
  return inv->is_enabled() && inv->is_online() && inv->ident_trusted();
}

float GrowattHub::headroom_up_(GrowattInverter *inv, const float *err) {
  if (inv->get_phases() >= 3) {
    // Spreads evenly over three phases, so the phase with the least headroom
    // decides. Moving that phase by E needs three times E in total.
    float worst = NAN;
    for (uint8_t i = 0; i < 3; i++) {
      if (std::isnan(err[i]))
        continue;
      if (std::isnan(worst) || err[i] < worst)
        worst = err[i];
    }
    return std::isnan(worst) ? 0 : worst * 3.0f;
  }
  uint8_t p = inv->get_phase();
  if (p > 2 || std::isnan(err[p]))
    return 0;
  return err[p];
}

float GrowattHub::excess_on_(GrowattInverter *inv, const float *err,
                             uint8_t phase) {
  if (phase > 2 || std::isnan(err[phase]))
    return 0;
  float e = fabsf(err[phase]);
  return inv->get_phases() >= 3 ? e * 3.0f : e;
}

// The active power register only takes whole percent, and apply_power_rate()
// rounds to it. A step under half a percent therefore changes nothing: the
// cycle spends a write, the inverter lands on the value it already had, and the
// next cycle sees the same state and repeats. Every step is rounded and floored
// at one so an iteration always moves something.
static const float MIN_EFFECTIVE_STEP = 1.0f;

float GrowattHub::step_for_(GrowattInverter *inv, float power_w, float gain) {
  // Without a trustworthy nameplate figure the proportional term cannot be
  // computed, so fall back to the smallest step rather than guessing.
  float step = this->min_step_;
  if (inv->has_valid_normal_power())
    step = gain * fabsf(power_w) / inv->get_normal_power() * 100.0f;
  if (step < this->min_step_)
    step = this->min_step_;
  if (step > this->max_step_)
    step = this->max_step_;
  step = roundf(step);
  if (step < MIN_EFFECTIVE_STEP)
    step = MIN_EFFECTIVE_STEP;
  return step;
}

// An inverter delivering less than this to the grid cannot make the export any
// smaller, whatever its setpoint says. A storage unit charging its battery at
// full PV power is exactly that case: 100 % commanded, nothing going out.
static const float MIN_INJECTING_W = 50.0f;

// Phase indices ordered by how badly they deviate, worst first. Acting on the
// worst phase before the others keeps a single bad phase from waiting behind
// two mild ones.
static void order_phases(const float *v, uint8_t *out) {
  out[0] = 0;
  out[1] = 1;
  out[2] = 2;
  for (uint8_t i = 0; i < 2; i++) {
    for (uint8_t j = i + 1; j < 3; j++) {
      float a = std::isnan(v[out[i]]) ? -1e9f : v[out[i]];
      float b = std::isnan(v[out[j]]) ? -1e9f : v[out[j]];
      if (b > a) {
        uint8_t t = out[i];
        out[i] = out[j];
        out[j] = t;
      }
    }
  }
}

void GrowattHub::control_power_() {
  uint32_t now = millis();

  // Off grid: the mains is gone, so export is impossible and every inverter is
  // needed at once to carry the house.
  if (!this->grid_available()) {
    if (now - this->last_step_ >= this->step_interval_) {
      this->last_step_ = now;
      if (this->absorber_ != nullptr)
        this->absorber_->release_all("off grid", true);
      this->set_all_(this->offgrid_rate_, "off grid, all inverters at maximum");
    }
    return;
  }

  // Meter gone while connected to the mains: we can no longer tell whether we
  // are exporting. What follows is a judgement call the site owner has to make,
  // so it is theirs to set rather than ours to assume.
  if (this->health_ == METER_OFFLINE) {
    if (this->offline_since_ == 0)
      this->offline_since_ = now;
    if (now - this->last_step_ < this->step_interval_)
      return;
    this->last_step_ = now;
    if (this->absorber_ != nullptr)
      this->absorber_->release_all("meter offline");
    if (!this->offline_logged_) {
      ESP_LOGW(TAG, "meter offline, last frame %u ms ago",
               (unsigned) this->meter_age_ms_);
      this->offline_logged_ = true;
    }

    if (this->offline_action_ == OFF_STOP) {
      this->set_all_(0, "meter offline, production stopped");
      return;
    }
    if (this->offline_action_ == OFF_HOLD) {
      this->set_ctrl_state_("meter offline, holding");
      return;
    }

    // OFF_DECAY: hold first, because most outages are brief and cutting a
    // healthy system for a lost frame is its own kind of failure. Only once the
    // meter has stayed gone does the setpoint start walking down.
    uint32_t gone = now - this->offline_since_;
    if (gone < this->offline_hold_ms_) {
      this->set_ctrl_state_("meter offline, holding");
      return;
    }
    bool moved = false;
    for (size_t i = 0; i < this->inverters_.size(); i++) {
      GrowattInverter *inv = this->inverters_[i];
      if (!inv->is_enabled() || !inv->is_online())
        continue;
      uint8_t safe = inv->get_safe_power_rate();
      uint8_t at = inv->get_power_percent();
      if (at <= safe)
        continue;
      float from = at;
      // One step at a time rather than straight to the safe rate: if the meter
      // comes back mid-descent, little has been lost.
      float target = from - this->min_step_;
      if (target < safe)
        target = safe;
      inv->apply_power_rate(target);
      ESP_LOGW(TAG, "meter gone %u s -> slot %u %.0f%% to %u%% (safe %u%%)",
               (unsigned) (gone / 1000), (unsigned) i, from,
               inv->get_power_percent(), safe);
      moved = true;
    }
    this->set_ctrl_state_(moved ? "meter offline, reducing to safe"
                                : "meter offline, at safe rate");
    return;
  }

  this->offline_since_ = 0;
  this->offline_logged_ = false;

  // A few missed frames are not a reason to move anything.
  if (this->health_ == METER_STALLED) {
    this->set_ctrl_state_("meter stalled, holding");
    return;
  }

  if (now - this->last_step_ < this->step_interval_) {
    if (this->refresh_interval_ > 0 &&
        now - this->last_refresh_ >= this->refresh_interval_) {
      this->last_refresh_ = now;
      ESP_LOGD(TAG, "refreshing setpoints (watchdog)");
      this->refresh_all_();
    }
    return;
  }
  this->last_step_ = now;
  this->last_refresh_ = now;

  if (this->meters_.empty())
    return;
  GrowattMeter *m = this->meters_[0];

  // Positive means importing on that phase, negative means exporting.
  float err[3];
  float volt[3];
  for (uint8_t i = 0; i < 3; i++) {
    err[i] = m->get_phase_power(i);
    volt[i] = m->get_phase_voltage(i);
  }

  float limit = this->values_[HUB_PHASE_V_HIGH];
  float line_limit = this->values_[HUB_LINE_V_HIGH];

  // Diagnostics only; the checks below decide per phase and per inverter. The
  // meter is the grid reference, but it is not the first to see a rise: the
  // drop across the AC cabling means an inverter measures more at its own
  // terminals than the meter does, and it is the inverter that trips.
  bool meter_over = false;
  for (uint8_t i = 0; i < 3; i++) {
    if (!std::isnan(volt[i]) && volt[i] > limit)
      meter_over = true;
  }
  bool any_inverter_over = false;
  for (auto *inv : this->inverters_) {
    if (!inv->is_enabled() || !inv->is_online())
      continue;
    float p = inv->peak_ac_voltage();
    float l = inv->peak_line_voltage();
    float pl = inv->ac_voltage_is_line() ? line_limit : limit;
    if ((!std::isnan(p) && p > pl) || (!std::isnan(l) && l > line_limit))
      any_inverter_over = true;
  }
  float export_cap = this->values_[HUB_GRID_EXPORT_LIMIT];
  bool hard_export = (export_cap > 0 && !std::isnan(this->export_w_) &&
                      this->export_w_ > export_cap);

  ESP_LOGD(TAG, "=== control cycle, meter %u ms old ===",
           (unsigned) this->meter_age_ms_);
  // Formatted rather than logged directly: the text sensors have to be fed
  // whether or not debug logging is compiled in, so the string is built once
  // and both consumers read it.
  char phase_line[160];
  snprintf(phase_line, sizeof(phase_line),
           "L1 %+.0f W %.1f V | L2 %+.0f W %.1f V | L3 %+.0f W %.1f V",
           err[0], volt[0], err[1], volt[1], err[2], volt[2]);
  ESP_LOGD(TAG, "  %s", phase_line);
  this->publish_text_(this->phase_ts_, phase_line);

  char grid_line[224];
  snprintf(grid_line, sizeof(grid_line),
           "import %.0f W (threshold %.0f), export %.0f W (threshold %.0f, "
           "cap %.0f%s), voltage limit %.1f V phase / %.1f V line%s%s",
           this->import_w_, this->import_threshold_, this->export_w_,
           this->export_threshold_, export_cap,
           hard_export ? ", EXCEEDED" : "", limit, line_limit,
           meter_over ? ", METER OVER" : "",
           any_inverter_over ? ", INVERTER OVER" : "");
  ESP_LOGD(TAG, "  %s", grid_line);
  this->publish_text_(this->grid_ts_, grid_line);

  // Before the voltage checks and the export cut: it only ever adds load or
  // takes output away, and the cut has to know what it is already handling.
  if (this->absorber_ != nullptr)
    this->absorber_->plan(err, now);

  for (size_t i = 0; i < this->inverters_.size(); i++) {
    GrowattInverter *inv = this->inverters_[i];
    if (!inv->is_enabled()) {
      ESP_LOGD(TAG, "  slot %u: disabled", (unsigned) i);
      continue;
    }
    if (!inv->is_online()) {
      ESP_LOGD(TAG, "  slot %u: %s, excluded from control", (unsigned) i,
               inv->health_text());
      continue;
    }
    if (!inv->ident_done()) {
      ESP_LOGD(TAG, "  slot %u: identifying, excluded from control",
               (unsigned) i);
      continue;
    }
    // Still listed, and still reducible: what follows is the picture the
    // controller has of this slot, and seeing it is how a bad identification
    // gets noticed.
    if (inv->ident_is_incomplete())
      ESP_LOGD(TAG, "  slot %u: identification incomplete, not raised or "
               "rebalanced until it succeeds", (unsigned) i);
    char wiring[8];
    if (inv->get_phases() >= 3)
      snprintf(wiring, sizeof(wiring), "3p");
    else
      snprintf(wiring, sizeof(wiring), "1p L%u", inv->get_phase() + 1);
    // The unit's own measurement, which is what its protection acts on and is
    // higher than the meter's by whatever the AC cabling drops. Labelled with
    // the convention so it is comparable to the right threshold at a glance.
    // Three phase units print all three registers; a single phase unit only
    // ever fills the first, whatever grid phase it is actually wired to.
    // Phase and line are different registers reporting different things, and a
    // MOD populates both at once. Printed separately rather than picked
    // between, because guessing which one a unit "uses" is what hid a bug.
    char volts[72];
    {
      char *w = volts;
      uint8_t n = inv->get_phases() >= 3 ? 3 : 1;
      for (uint8_t q = 0; q < n; q++) {
        float v = inv->get_ac_voltage(q);
        // A unit in standby reports a real zero; one that has published nothing
        // reports nothing. Those are different states.
        if (std::isnan(v))
          w += snprintf(w, sizeof(volts) - (w - volts), "%s-", q ? "/" : "");
        else
          w += snprintf(w, sizeof(volts) - (w - volts), "%s%.1f", q ? "/" : "",
                        v);
      }
      w += snprintf(w, sizeof(volts) - (w - volts), " %s",
                    inv->ac_voltage_is_line() ? "Vll" : "Vph");
      float l = inv->peak_line_voltage();
      if (!std::isnan(l) && l > 0)
        snprintf(w, sizeof(volts) - (w - volts), " / %.1f Vll", l);
    }
    // Only where a battery was found, and only once it has been read: SOC is
    // what decides whether a storage unit can still produce after dark.
    char soc[40] = "";
    if (inv->get_has_battery() && !std::isnan(inv->get_battery_soc()))
      snprintf(soc, sizeof(soc), ", SOC %.0f%%%s", inv->get_battery_soc(),
               inv->charging_priority() ? " (charging first)" : "");
    char summary[240];
    snprintf(summary, sizeof(summary),
             "%s, rate %u%% [%u..%u], injecting %.0f W%s, %s, "
             "derating %u (%s), can produce more %s, %+.0f W of room to grow",
             wiring, inv->get_power_percent(),
             inv->get_min_power_rate(), inv->get_max_power_rate(),
             std::isnan(inv->get_grid_power()) ? 0.0f : inv->get_grid_power(),
             soc, volts, inv->get_derating_mode(), inv->get_derating_text(),
             inv->can_produce_more() ? "yes" : "no",
             this->headroom_up_(inv, err));
    ESP_LOGD(TAG, "  slot %u: %s", (unsigned) i, summary);
    inv->publish_control_summary(summary);
  }

  // ---- above the contractual export cap: cut everything at once ----
  // Per phase trimming is the right shape for ordinary export, but a breach of
  // a contractual limit is a different problem: one inverter per cycle is far
  // too slow, so every unit feeding the grid comes down together.
  if (hard_export) {
    bool cut = false;
    for (size_t i = 0; i < this->inverters_.size(); i++) {
      GrowattInverter *inv = this->inverters_[i];
      if (!inv->is_enabled() || !inv->is_online())
        continue;
      if (inv->get_power_percent() <= inv->get_min_power_rate())
        continue;
      float out = inv->get_grid_power();
      if (std::isnan(out) || out < MIN_INJECTING_W)
        continue;
      float from = inv->get_power_percent();
      inv->apply_power_rate(from - this->max_step_);
      this->set_decision_(true, "export %.0f W over the %.0f W cap -> slot %u %.0f%% to %u%%",
                          this->export_w_, export_cap, (unsigned) i, from,
                          inv->get_power_percent());
      cut = true;
    }
    if (cut) {
      this->set_ctrl_state_("over export limit, reducing");
      return;
    }
  }

  // ---- voltage check 1: the meter sees a phase over the limit ----
  // Only phase voltages are consulted. The meter's line to line block is a
  // separate transaction and an optional one, so depending on it would make a
  // safety check conditional on which sensors happen to be declared - and on a
  // three phase meter the line figures are derived from these anyway.
  //
  // Everything feeding that phase comes down, three phase units included: they
  // cannot trim one phase alone, but they are still injecting into it, and the
  // alternative is leaving the rise to the hardware protection.
  int8_t worst = -1;
  for (uint8_t i = 0; i < 3; i++) {
    if (std::isnan(volt[i]) || volt[i] <= limit)
      continue;
    if (worst < 0 || volt[i] > volt[worst])
      worst = (int8_t) i;
  }
  if (worst >= 0) {
    bool cut = false;
    for (size_t i = 0; i < this->inverters_.size(); i++) {
      GrowattInverter *inv = this->inverters_[i];
      if (!inv->is_enabled() || !inv->is_online())
        continue;
      if (inv->get_phases() < 3 && inv->get_phase() != (uint8_t) worst)
        continue;
      if (inv->get_power_percent() <= inv->get_min_power_rate())
        continue;
      float from = inv->get_power_percent();
      inv->apply_power_rate(from - this->min_step_);
      this->set_decision_(true, "L%d at %.1f V, above the %.1f V limit -> slot %u %.0f%% to %u%%",
                          worst + 1, volt[worst], limit, (unsigned) i, from,
                          inv->get_power_percent());
      cut = true;
    }
    if (cut) {
      this->set_ctrl_state_("grid voltage high, reducing");
      return;
    }
  }

  // ---- voltage check 2: an inverter sees more at its own terminals ----
  // The drop across the AC cabling means a unit can be over its trip threshold
  // while the meter still reads normal. Only the offending unit is touched;
  // nothing else is contributing to what it measures.
  {
    bool cut = false;
    for (size_t i = 0; i < this->inverters_.size(); i++) {
      GrowattInverter *inv = this->inverters_[i];
      if (!inv->is_enabled() || !inv->is_online())
        continue;
      auto h = inv->voltage_headroom(limit, line_limit);
      if (std::isnan(h.headroom) || h.headroom >= 0)
        continue;
      if (inv->get_power_percent() <= inv->get_min_power_rate())
        continue;
      float from = inv->get_power_percent();
      inv->apply_power_rate(from - this->min_step_);
      this->set_decision_(
          true, "slot %u at %.1f V%s on its own terminals, above the %.1f V %s "
          "%slimit -> %.0f%% to %u%%",
          (unsigned) i, h.value, h.mean ? " (10 min mean)" : "", h.limit,
          h.line ? "line" : "phase", h.factory ? "factory " : "", from,
          inv->get_power_percent());
      cut = true;
    }
    if (cut) {
      this->set_ctrl_state_("inverter voltage high, reducing");
      return;
    }
  }

  // ---- priority zero: stop exporting, worst phase first ----
  // Every watt injected costs money, so this runs before anything else and
  // before any thought of raising production. The inverter list is walked
  // backwards here: the last declared unit is the least important one, so it
  // is the first to give way.
  float exported[3];
  for (uint8_t i = 0; i < 3; i++)
    exported[i] = std::isnan(err[i]) ? NAN : -err[i];

  uint8_t order[3];
  order_phases(exported, order);

  bool acted = false;
  for (uint8_t k = 0; k < 3; k++) {
    uint8_t p = order[k];
    if (std::isnan(exported[p]) || exported[p] <= this->export_threshold_)
      continue;
    if (this->absorber_ != nullptr &&
        this->absorber_->defers_export(p, exported[p], now)) {
      ESP_LOGD(TAG, "  L%u exporting %.0f W, left to the battery there", p + 1,
               exported[p]);
      continue;
    }

    // Two rounds: single phase units wired to this phase first, because
    // trimming a three phase unit would also cut phases that may still be
    // importing.
    GrowattInverter *chosen = nullptr;
    bool chosen_single = false;
    for (uint8_t round = 0; round < 2 && chosen == nullptr; round++) {
      for (int i = (int) this->inverters_.size() - 1; i >= 0; i--) {
        GrowattInverter *inv = this->inverters_[i];
        if (!inv->is_enabled() || !inv->is_online())
          continue;
        if (inv->get_power_percent() <= inv->get_min_power_rate())
          continue;
        // Only units actually feeding the grid can shrink the export.
        float out = inv->get_grid_power();
        if (std::isnan(out) || out < MIN_INJECTING_W) {
          if (round == 0)
            ESP_LOGD(TAG, "  slot %u injects %.0f W, cannot help with L%u",
                     (unsigned) i, std::isnan(out) ? 0.0f : out, p + 1);
          continue;
        }
        bool single_here = inv->get_phases() < 3 && inv->get_phase() == p;
        bool three_phase = inv->get_phases() >= 3;
        if (round == 0 && !single_here)
          continue;
        if (round == 1 && !three_phase)
          continue;
        chosen = inv;
        chosen_single = single_here;
        break;
      }
    }
    if (chosen == nullptr) {
      ESP_LOGD(TAG, "  L%u exporting %.0f W but no inverter can be reduced",
               p + 1, exported[p]);
      continue;
    }

    float power = this->excess_on_(chosen, err, p);
    float step = this->step_for_(chosen, power, this->decrease_gain_);
    float from = chosen->get_power_percent();
    chosen->apply_power_rate(from - step);
    this->set_decision_(
        false, "L%u exporting %.0f W -> %s inverter down %.1f%%, %.0f%% to %u%%",
        p + 1, exported[p], chosen_single ? "single phase" : "three phase",
        step, from, chosen->get_power_percent());
    acted = true;
  }
  if (acted) {
    this->set_ctrl_state_("reducing to stop export");
    return;
  }

  // Rebalancing runs before the increase pass, not after it.
  //
  // It used to be the last resort, and in practice that meant it almost never
  // ran: the increase pass only needs a few watts of headroom on the tightest
  // phase to justify a one percent step, so it consumed exactly the margin
  // rebalancing needed to trigger, cycle after cycle. Measured over 22 control
  // cycles on the development system, rebalancing fired once - and that once
  // took the tightest phase from 16 W of headroom to 626 W, which is the
  // difference between three phase units being able to add 48 W and 1878 W.
  //
  // What makes it safe to run first is the target below. Trading is bounded by
  // what the three phase units can actually absorb, so when nothing can take
  // the slack the target collapses and nothing is traded. Without that bound,
  // putting rebalancing first would walk the single phase units down to zero.
  if (this->rebalance_) {
    // A three phase unit spreads evenly, so what it can add is decided by the
    // phase with the least room - and by that phase alone. Trading a single
    // phase unit down on any other phase raises a figure that was never the
    // constraint: the minimum does not move, the three phase units gain
    // nothing, and the traded production is simply lost. Measured on the
    // development system at L1 +0 W, L2 +1966 W, L3 +2070 W, the old code read
    // the busiest phase as the target and walked the L2 unit down one percent
    // per cycle for eight consecutive cycles while L1 - the phase that was
    // actually pinning both three phase units at zero headroom - had no
    // reducible unit on it at all. Hence: only the binding phase is traded.
    uint8_t bind = 3;
    float low = NAN, second = NAN, busiest = NAN;
    for (uint8_t p = 0; p < 3; p++) {
      if (std::isnan(err[p]))
        continue;
      if (std::isnan(busiest) || err[p] > busiest)
        busiest = err[p];
      if (std::isnan(low) || err[p] < low) {
        second = low;
        low = err[p];
        bind = p;
      } else if (std::isnan(second) || err[p] < second) {
        second = err[p];
      }
    }
    if (low < 0)
      low = 0;

    // Only units whose output is actually held back by our setpoint count: one
    // producing 388 W of a 24000 W allowance will not produce more because we
    // allow more, however large its nameplate.
    float takers = 0;
    for (auto *inv : this->inverters_) {
      if (controllable_(inv) && inv->get_phases() >= 3 &&
          inv->can_produce_more())
        takers += inv->available_headroom();
    }

    // Raising the binding phase past the second lowest buys nothing either:
    // that phase becomes the constraint instead. Whatever is still needed after
    // this trade is the next cycle's problem, by which time the minimum has
    // moved and the arithmetic is done again on the new one.
    float target = low + takers / 3.0f;
    if (!std::isnan(second) && target > second)
      target = second;
    float free_up = target - low;

    if (bind < 3 && !std::isnan(busiest) && busiest > this->import_threshold_ &&
        free_up > this->rebalance_threshold_) {
      bool traded = false;
      for (int i = (int) this->inverters_.size() - 1; i >= 0; i--) {
        GrowattInverter *inv = this->inverters_[i];
        if (!controllable_(inv))
          continue;
        if (this->absorber_ != nullptr && this->absorber_->holds(inv))
          continue;
        if (inv->get_phases() >= 3 || inv->get_phase() != bind)
          continue;
        if (inv->get_power_percent() <= inv->get_min_power_rate())
          continue;
        float out = inv->get_grid_power();
        if (std::isnan(out) || out < MIN_INJECTING_W)
          continue;
        if (!inv->may_move(-1, now, this->settle_ms_)) {
          ESP_LOGD(TAG, "  slot %u: raised %u ms ago, not trading it down yet",
                   (unsigned) i, (unsigned) inv->since_last_move(now));
          continue;
        }

        float step = this->step_for_(inv, free_up, this->decrease_gain_);
        float from = inv->get_power_percent();
        inv->apply_power_rate(from - step);
        this->set_decision_(
            false, "L%u is the binding phase at %.0f W; freeing %.0f W there "
            "buys the three phase units %.0f W - trading slot %u down %.1f%% "
            "(%.0f%% to %u%%)",
            bind + 1, low, free_up, free_up * 3.0f, (unsigned) i, step, from,
            inv->get_power_percent());
        traded = true;
        break;
      }
      if (traded) {
        this->set_ctrl_state_("rebalancing phases");
        return;
      }
      ESP_LOGD(TAG, "  L%u is binding with %.0f W to free, but no single phase "
               "unit there can give it up", bind + 1, free_up);
    }
  }

  // ---- then one increase, whichever inverter can absorb the most ----
  // Comparing usable power rather than applying a fixed preference settles the
  // single versus three phase question on its own: with the import spread
  // evenly a three phase unit covers three times the weakest phase, which beats
  // any single phase unit, while a lopsided import makes the single phase unit
  // on the heavy phase the better choice.
  //
  // Grid side room is only half the question, and on its own it is the half
  // that misleads. A MOD 40K at 37 % producing 2.4 kW has 3.2 kW of grid room
  // by that measure, so the controller walked it 37 -> 41 -> 45 -> 49 -> 53 ->
  // 57 -> 60 % over six cycles while its output fell from 2465 to 2249 W with
  // the afternoon sun. The setpoint was never what held it back. So the score
  // is bounded by available_headroom(), which is deliberately zero whenever
  // our own limit is not what the unit is pressing against.
  //
  // A unit with no estimate is not proven PV limited, only unproven, so it
  // stays eligible as a probe: one minimum step, no more often than the settle
  // time, and only when nothing better is on offer. If the setpoint really is
  // the constraint the probe makes the unit clip, the estimate appears, and it
  // becomes a full candidate on its own.
  //
  // A unit whose battery is below its charge priority SOC, with sun on the
  // panels, comes after all of that - after even a probe. Every watt it adds is
  // taken from its own battery, while a unit without one adds from PV that would
  // otherwise be curtailed, so the same import is covered at no cost to the
  // charge. It stays a candidate for when nothing else can help, but only for
  // the PV it is not already sending out: raised past that it would discharge,
  // which is the opposite of what the threshold asks for.
  GrowattInverter *best = nullptr;
  size_t best_i = 0;
  float best_power = 0;
  GrowattInverter *probe = nullptr;
  size_t probe_i = 0;
  float probe_power = 0;
  GrowattInverter *charging = nullptr;
  size_t charging_i = 0;
  float charging_power = 0;

  for (size_t i = 0; i < this->inverters_.size(); i++) {
    GrowattInverter *inv = this->inverters_[i];
    if (!controllable_(inv))
      continue;
    if (this->absorber_ != nullptr && this->absorber_->holds(inv))
      continue;
    if (inv->get_power_percent() >= inv->get_max_power_rate())
      continue;
    if (!inv->can_produce_more())
      continue;

    // Raising output raises voltage, so an inverter on a phase already near
    // the limit must not be pushed further. Its own terminals count as well as
    // the meter's view, and against the threshold in its own convention.
    bool blocked = false;
    auto own_h = inv->voltage_headroom(limit, line_limit);
    if (!std::isnan(own_h.headroom) && own_h.headroom < 0) {
      blocked = true;
      ESP_LOGD(TAG, "  slot %u: blocked, own %s %.1f V over the %.1f V %slimit",
               (unsigned) i, own_h.mean ? "10 min mean" : "terminals",
               own_h.value, own_h.limit, own_h.factory ? "factory " : "");
    }
    if (inv->get_phases() >= 3) {
      for (uint8_t q = 0; q < 3; q++)
        if (!std::isnan(volt[q]) && volt[q] > limit)
          blocked = true;
    } else {
      uint8_t p = inv->get_phase();
      if (p < 3 && !std::isnan(volt[p]) && volt[p] > limit)
        blocked = true;
    }
    if (blocked) {
      ESP_LOGD(TAG, "  slot %u: blocked, grid voltage above %.1f V",
               (unsigned) i, limit);
      continue;
    }

    float power = this->headroom_up_(inv, err);
    if (power <= this->import_threshold_)
      continue;

    if (!inv->may_move(1, now, this->settle_ms_)) {
      ESP_LOGD(TAG, "  slot %u: cut %u ms ago, letting it settle before "
               "raising it again", (unsigned) i,
               (unsigned) inv->since_last_move(now));
      continue;
    }

    if (inv->charging_priority()) {
      float surplus = inv->pv_surplus();
      if (surplus <= this->import_threshold_) {
        ESP_LOGD(TAG, "  slot %u: SOC %.0f%% below %u%%, no PV beyond its output "
                 "to give, left to charge", (unsigned) i, inv->get_battery_soc(),
                 inv->get_charge_priority_soc());
        continue;
      }
      if (power > surplus) {
        ESP_LOGD(TAG, "  slot %u: SOC %.0f%% below %u%%, %.0f W of grid room "
                 "but only %.0f W of PV surplus", (unsigned) i,
                 inv->get_battery_soc(), inv->get_charge_priority_soc(), power,
                 surplus);
        power = surplus;
      }
      if (charging == nullptr || power > charging_power) {
        charging = inv;
        charging_i = i;
        charging_power = power;
      }
      continue;
    }

    float room = inv->available_headroom();
    if (room <= 0) {
      if (!inv->probe_due(now, this->settle_ms_)) {
        ESP_LOGD(TAG, "  slot %u: no capability estimate, probe not due yet",
                 (unsigned) i);
        continue;
      }
      // Strictly greater keeps declaration order as the tie breaker.
      if (probe == nullptr || power > probe_power) {
        probe = inv;
        probe_i = i;
        probe_power = power;
      }
      continue;
    }
    if (power > room) {
      ESP_LOGD(TAG, "  slot %u: %.0f W of grid room but only %.0f W the unit "
               "can use", (unsigned) i, power, room);
      power = room;
    }
    if (best == nullptr || power > best_power) {
      best = inv;
      best_i = i;
      best_power = power;
    }
  }

  bool probing = false;
  if (best == nullptr && probe != nullptr) {
    best = probe;
    best_i = probe_i;
    best_power = probe_power;
    probing = true;
    probe->note_probe(now);
  }
  bool from_surplus = false;
  if (best == nullptr && charging != nullptr) {
    best = charging;
    best_i = charging_i;
    best_power = charging_power;
    from_surplus = true;
  }

  if (best != nullptr) {
    float step = probing ? this->min_step_
                         : this->step_for_(best, best_power,
                                           this->increase_gain_);
    // A surplus is a hard bound, not a target to be scaled: with a gain above
    // one, or the minimum step on a small surplus, the proportional step would
    // carry the setpoint past what PV can deliver and into the battery.
    if (from_surplus && best->has_valid_normal_power()) {
      float cap = floorf(best_power / best->get_normal_power() * 100.0f);
      if (cap < 1.0f) {
        ESP_LOGD(TAG, "  slot %u: %.0f W of PV surplus is under one percent of "
                 "its nameplate, left to charge", (unsigned) best_i, best_power);
        this->set_ctrl_state_("balanced");
        return;
      }
      if (step > cap)
        step = cap;
    }
    // Close to the limit, creep. The proportional step is sized from a power
    // error, which says nothing about how much voltage headroom is left, and a
    // 20 % jump here simply lands back above the limit next cycle.
    float near_v = NAN;
    float near_limit = limit;
    if (best->get_phases() >= 3) {
      for (uint8_t q = 0; q < 3; q++)
        if (!std::isnan(volt[q]) && (std::isnan(near_v) || volt[q] > near_v))
          near_v = volt[q];
    } else {
      uint8_t p = best->get_phase();
      if (p < 3)
        near_v = volt[p];
    }
    // Compare like with like by measuring each source's distance to its own
    // limit, then keep whichever is closest.
    {
      auto bh = best->voltage_headroom(limit, line_limit);
      if (!std::isnan(bh.headroom) &&
          (std::isnan(near_v) || bh.headroom < (near_limit - near_v))) {
        near_v = bh.value;
        near_limit = bh.limit;
      }
    }
    if (!std::isnan(near_v) && near_v > near_limit - this->voltage_soft_margin_ &&
        step > this->min_step_) {
      ESP_LOGD(TAG, "  step capped: %.1f V is within %.1f V of the %.1f V limit",
               near_v, this->voltage_soft_margin_, near_limit);
      step = this->min_step_;
    }
    float from = best->get_power_percent();
    best->apply_power_rate(from + step);
    this->set_decision_(
        false, "%.0f W coverable by slot %u (%s)%s -> up %.1f%%, %.0f%% to %u%%",
        best_power, (unsigned) best_i,
        best->get_phases() >= 3 ? "three phase" : "single phase",
        probing        ? ", probing for its limit"
        : from_surplus ? ", from PV surplus only, battery charging first"
                       : "",
        step,
        from, best->get_power_percent());
    this->set_ctrl_state_(probing ? "probing for headroom"
                                  : "raising to cover import");
    return;
  }

  // ---- last resort: rebalance the phases ----
  // Nothing could be raised, which normally means a three phase unit is pinned
  // by whichever phase has the least headroom. Single phase inverters loading
  // the quieter phases are what keeps that headroom small, so giving up some of
  // their output buys three times as much from a three phase unit. Every phase
  // meaningfully below the busiest one is treated, because two lightly loaded
  // phases block just as effectively as one.
  //
  this->set_ctrl_state_("balanced");
}

void GrowattHub::update() {
  this->update_meter_health_();
  this->update_aggregates_();
  this->update_conditions_();

  // Each inverter keeps to its own factory protection, less this margin, and
  // takes the restart delay the hub asks for.
  for (auto *inv : this->inverters_) {
    inv->set_voltage_margin(this->inverter_v_margin_);
    inv->set_restart_delay_target(this->restart_delay_s_);
  }

  // A reboot starts everything at zero, so the inverters are never left running
  // unsupervised at whatever they had before we lost track of them. This is the
  // only place production is reset on our initiative: once running, the
  // setpoint is the controller's to move, and a device coming back from a
  // comms outage keeps whatever it had rather than starting over.
  if (!this->started_) {
    this->started_ = true;
    this->last_step_ = millis();
    this->last_refresh_ = millis();
    this->set_all_(0, "starting up");
    return;
  }
  this->control_power_();
  if (this->absorber_ != nullptr)
    this->absorber_->tick(millis());
}

void GrowattHub::dump_config() {
  ESP_LOGCONFIG(TAG, "Growatt Master: %u inverter slot(s) of %u, %u meter(s)",
                (unsigned) this->inverters_.size(), this->max_inverters_,
                (unsigned) this->meters_.size());
  ESP_LOGCONFIG(TAG, "  grid phase voltage: %.1f .. %.1f V",
                this->values_[HUB_PHASE_V_LOW],
                this->values_[HUB_PHASE_V_HIGH]);
  ESP_LOGCONFIG(TAG, "  grid line voltage: %.1f .. %.1f V",
                this->values_[HUB_LINE_V_LOW], this->values_[HUB_LINE_V_HIGH]);
  ESP_LOGCONFIG(TAG, "  inverter voltage margin: %.1f V (phase), restart delay %u s",
                this->inverter_v_margin_, this->restart_delay_s_);
  ESP_LOGCONFIG(TAG, "  UPS load max: %.0f %% (avg %.0f %%)",
                this->values_[HUB_UPS_MAX_LOAD],
                this->values_[HUB_UPS_MAX_LOAD_AVG]);
  ESP_LOGCONFIG(TAG, "  battery SOC: %.0f .. %.0f %%",
                this->values_[HUB_BATTERY_SOC_MIN],
                this->values_[HUB_BATTERY_SOC_MAX]);
  ESP_LOGCONFIG(TAG, "  meter stalled after %u ms, offline after %u ms",
                (unsigned) this->stalled_ms_, (unsigned) this->offline_ms_);
  ESP_LOGCONFIG(TAG, "  slot startup grace: %u ms from the first request sent",
                (unsigned) this->startup_grace_ms_);
  // The controller only acts on a hub update, so the interval it really runs
  // at is step_interval rounded up to the next multiple of update_interval.
  ESP_LOGCONFIG(TAG,
                "  polled every %u ms, control step %u ms (effective %u ms), "
                "refresh %u ms",
                (unsigned) this->get_update_interval(),
                (unsigned) this->step_interval_,
                (unsigned) (this->get_update_interval() == 0
                                ? this->step_interval_
                                : ((this->step_interval_ +
                                    this->get_update_interval() - 1) /
                                   this->get_update_interval()) *
                                      this->get_update_interval()),
                (unsigned) this->refresh_interval_);
  ESP_LOGCONFIG(TAG, "  gain %.2f up / %.2f down, step %.1f..%.1f %%",
                this->increase_gain_, this->decrease_gain_, this->min_step_,
                this->max_step_);
  // Both of these decide how fast the controller may raise anything, and both
  // are pushed down into the inverters at boot, so a bad value here shows up as
  // a slow ramp rather than as an error. Print them where a slow ramp is
  // diagnosed from.
  ESP_LOGCONFIG(TAG,
                "  settle %u ms, capability binding above %.2f of the implied "
                "limit, estimate valid %u s",
                (unsigned) this->settle_ms_,
                this->values_[HUB_CAPABILITY_RATIO],
                (unsigned) lroundf(this->values_[HUB_CAPABILITY_WINDOW]));
}

}  // namespace growatt_master
}  // namespace esphome
