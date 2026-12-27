# Working on this project with Claude

This component was written from scratch with Claude AI, over a long series of
build, test and correct cycles against real hardware. This file exists so the
next person, working with Claude or not, starts from what was learned rather
than from the protocol document alone.

Read the "Hard won facts" section before changing any register handling. Most
of it contradicts the official documentation, and all of it was verified on
real inverters.

## What the component is

An ESPHome external component that replaces a Growatt ShineMaster: it manages
several Growatt inverters and Eastron smart meters over Modbus RTU - on one bus
or on two, one per device family - and runs a self-consumption controller that
keeps the property from exporting.

Development hardware, at 9600 baud:

| Unit | Model | DTC | Notes |
|---|---|---|---|
| growatt01 | MID 40KTL3-X | 5001 | three phase, 8 trackers, 4 connected, grid tie |
| growatt02 | SPH 10000TL3 BH-UP | 3601 | three phase, storage, UPS |
| growatt03 | MIN 6000TL-XH | 5100 | single phase, 2 strings, ARK pack on a BDC |
| growatt04 | MIN 6000TL-XH | 5100 | single phase, 2 strings, ARK pack on a BDC |
| growatt05 | MIN 6000TL-XH | 5100 | single phase, 2 strings, ARK pack on a BDC |
| grid meter | Eastron SDM630 | — | three phase, own RS485 bus |
| EV meter | Eastron SDM630 | — | three phase, inverter bus |

All five inverters are reached over `modbus_tcp` through their WiLAN-X2
dongles, one hub each. growatt01 powers down overnight; a slot that stops
answering after dark is expected behaviour on it, not a fault.

## File layout

```
components/growatt_master/
  __init__.py            all schemas and code generation
  growatt_master.h/.cpp  hub: thresholds, aggregates, controller
  growatt_inverter.h/.cpp  one inverter, its entities
  growatt_meter.h/.cpp     one meter, its entities
  growatt_absorber.h/.cpp  charges batteries from the grid to make room
```

The hub forward declares the inverter and meter classes and only dereferences
them in its `.cpp`, which is what keeps the includes acyclic.

Three tables have to stay in step between Python and C++, and nothing checks
them at compile time: `SettingField` / `SETTING_ADDR` / `SETTING_SCALE`, the
sensor kind indices (`KIND_*`, `MK_*`), and the enum orders mirrored at the top
of `__init__.py`. Reordering one without the others silently writes the wrong
register.

## Hard won facts about the protocol

These cost real debugging time. None of them are in the manufacturer document,
and several contradict it.

### Not every register a model has is one it will let you write

A MIN answers exception 1 to a write at holding 19, the reconnect delay, that a
MID accepts. The register is there and reads back a sensible 30; it is the write
the firmware refuses. So "the register exists" is not a test for "the register
is writable", any more than "it answered" is a test for "it is implemented".

An exception is a capability answer rather than a transient fault, so the
address is recorded and not written again until the next identification. Without
that, every protection pass would repeat the same futile write and fill the log.

There is a second thing hiding in this. An exception arriving during a write was
falling through to `advance_(false)`, the identification path, because nothing
checked `writing_` first - so a rejected write also advanced a state machine it
had nothing to do with. Write handling belongs before the poll and dump cases,
not after.

### Absent registers answer with zeros, not exceptions

A Growatt inverter asked for a register it does not implement usually replies
with zeros rather than raising a Modbus exception. **"Did it answer" is never a
capability test.** Every probe must inspect the returned data.

The one observed exception: input registers at 3000 on an SPH do raise
exception 2, while holding registers at 3000 return zeros. Behaviour is not
even consistent within one unit.

### The two storage families share entities, not registers

`storage_family` is the single biggest branch in the component. SPH keeps its
storage data in the 1000 input block; TL-XH keeps its in the 3125 block, and the
two are mutually exclusive - a unit that answers one has nothing at the other.
The entity set is deliberately the same on both where the data exists, so the
YAML side does not have to know which family a slot is, but the coverage is not
the same and pretending otherwise produces sensors that are quietly always zero.
`README.md` carries the field matrix: blocks, settings and entities against the
three families, with the models that land in each. Keep it current when a
register moves - it is the only place the difference is written down as a whole
rather than scattered over branch conditions. It is organised by family and not
by model on purpose: nothing in the component keys off a model name, so a MID
TL3-X and a MOD TL3-X are the same device to every address in it, and a MID
TL3-XH is a MIN TL-XH, with one exception noted there and repeated below.

Two consequences are worth stating here because they are not obvious from the
matrix:

**The 1070 settings block is read on any storage slot, including a TL-XH.**
`IDENT_SETTINGS` is gated on `has_storage`, not on the family, and a TL-XH
answers holding 1070..1108 with zeros rather than an exception - the general
rule above, in its most expensive form. Grid-first and battery-first rates, stop
SOCs, AC charge and both time windows therefore exist as entities on a MIN
TL-XH, read back as zero, and accept writes that go nowhere. The family has the
same functions in its own holding block - 3036 and 3037 for the grid-first rate
and stop SOC, 3047 to 3049 for the battery-first rate, stop SOC and AC charge,
with two register time windows at 3038..3045 and 3050..3059 - and `README.md`
carries the map. The entities of a TL-XH are pointed there.

The fix is not to hide the entities on a TL-XH but to re-point them, which needs
`SETTING_ADDR` to become per family rather than one flat table, with a zero
entry meaning "this family does not have it" so an entity that cannot work is
absent rather than decorative. That is the same change that would let the
priority at input 3144 - already inside the slow block at offset 19, already
read and discarded every cycle - be published as the read back of what actually
took effect.

The window model differs, and that is the part that does not map onto the
existing entities. An SPH decides a period's priority by which block it is in -
three grid-first periods at 1080, three battery-first at 1100 - while a TL-XH
keeps nine windows in one list and puts the priority inside each entry, in bits
13 and 14 of the start word, with the enable in bit 15 and the hour squeezed
into bits 8 to 12. So `WindowMode` as a block selector is an SPH concept; on the
other family it is a property of the window.

The agreed shape is three periods per mode on both families, `WindowMode` gaining
a load-first member, and the family deciding only how a (mode, period) pair
becomes an address: on an SPH the mode picks the block - 1080 grid first, 1100
battery first, 1110 load first, three registers per period in each - on a TL-XH
it picks which third of the nine windows and is written into the priority bits.
The load-first block is the reason `HO_SETTINGS_CNT` has to grow from 39 to 49:
1070..1118 is still a single read, and stopping at 1108 was only ever an
artefact of not knowing the block was there. That
convention is ours, not the firmware's - any window there may carry any
priority - so it has one obligation attached: never enforce it on read.
ShinePhone can and does write a different arrangement, and rewriting it at
identification is the same mistake as a switch restoring its state into a live
register. Publish what is there, warn once when an enabled window disagrees with
its slot, correct it when that window is next written - which is what applying a
mode does, since the flags share a word with the start time and a write has to
compose them either way.

Two write rules are not optional. The hour needs masking with 0x1F or the flags
read as part of it - an enabled 07:35 grid-first window returns 135 hours to the
SPH parser. And the flags have to be carried forward on every write, or changing
a start time turns the window off. The SPH lesson still applies to the block as
a whole: a change the firmware does not accept is swallowed, not refused.

**`battery_capacity` is a raw register with a unit bolted on.** It is input
1090, published as kWh, on SPH only. 1090 sits immediately after the BMS group
(SOC, voltage, current, temperature at 1086..1089), where Growatt's map
continues with current and gauge figures rather than energy, and on the
development fleet it reads 25.0 against 7 ARK 2.5H modules - 17.5 kWh installed.
A number that plausible as amperes and that implausible as kilowatt hours is not
a scale error, it is the wrong register. Installed energy is derivable and
already computed internally for `ups_max_power`: `battery_modules *
module_capacity`, where the module count comes from pack voltage.

### The Storage family deviates from the documented map

Everything below is correct on MID and MIN units and wrong on SPH:

| Register | Documented | On SPH |
|---|---|---|
| 44 (TP) | trackers and phases | garbage, `0x00C9` |
| 6-7 (normal power) | 0.1 VA | whole VA, so ten times low |
| 125-132 (INV Type) | model string | all zeros |
| 183 (PvStrScan) | string count | 0 |
| 185 (PackNum) | battery modules | 0 even with a working battery |
| 112-115 | warning codes | AC charge energy |
| 40-41, 44-45, 48-49 (Pac1-3) | power per phase | whole output in Pac1, zeros in Pac2 and Pac3 |

When something reads implausibly on one model and correctly on another, assume
the Storage family is the odd one out and check there first.

The nameplate case is handled without a model list: a figure under 500 VA is
multiplied by ten, and anything outside 500 VA to 100 kVA is marked invalid so
the controller falls back to fixed steps instead of scaling by nonsense.

### Capabilities come from measurements, not declarations

Because of the above, the component detects rather than looks up:

- **Phases**: count grid voltages above 10 V at input 38, 42, 46. Two or more
  means three phase.
- **Strings**: count PV inputs above 10 V at 3, 7, 11, ... Keep the *highest
  populated index*, not the number of populated ones, so a gap in the middle
  does not shift the later strings down. Keep the highest count ever seen,
  because strings read zero at night.
- **Storage**: read holding 1000-1060 and OR the first eight words together.
  The battery configuration defaults there are non-zero on storage units.
- **UPS**: bit 0 of holding 1060, only meaningful once storage is confirmed.
- **Battery present**: input 1013 and 1014, live voltage and SOC. `PackNum` is
  useless.

`TP` (holding 44) is filtered for plausibility — low byte 1 or 3, high byte 1
to 8 — and then used only to fill gaps no measurement can: the installed
tracker count always, and the phase count only when the inverter is off grid
and there are no voltages to count.

### Per phase AC power is not per phase on every unit

The SPH 10000TL3 reports its whole AC output in Pac1 and leaves Pac2 and Pac3
at zero, while Iac2 and Iac3 carry real current — so the phases are genuinely
working and it is only the power registers that are not what the map says. A
MID 40K on the same bus populates all three correctly, so this is not a
property of three phase units and must not be keyed off the phase count.

Detection needs all three of: current present on at least two phases, power
present on exactly the first, and that first figure sitting within 10 % of the
total AC output at input 35-36. The picture has to hold for three consecutive
cycles before it is latched, and it stays latched until the next
identification, so the conclusion survives the night when nothing can be
measured.

The repeat requirement is the real defence, because the obvious guard is
weaker than it looks. The tolerance check is nearly vacuous on its own: if Pac2
and Pac3 both read under a watt then Pac1 equals the total by arithmetic,
whatever the register means. What actually goes wrong is an inverter idling at
first light with reactive current on every phase and active power still
rounding to zero — currents present, one power register populated, Pac1
matching the total. That is the shape being searched for, produced by a
perfectly normal unit.

`phase_power_detect_threshold` (default 100 W, per inverter) is the output
below which the question is simply not asked, because no answer there could
mean anything. Setting it to 0 is allowed and leans entirely on the three
confirmations; it is only safe on a unit that never idles with reactive current
flowing. Lower it for a small inverter whose normal output never reaches 100 W,
raise it if the warning ever appears on a unit that is fine.

When it fires, all three per phase power sensors are published as NaN, not just
the two reading zero: Pac1 is the total, not the first phase's share of it, and
the total already has its own sensor in `grid_active_power`. Voltages and
currents keep being published normally.

The controller is unaffected either way — it works from the meter for per phase
figures and only ever asks an inverter for its total output.

### `real_power_percent` (input 101) reads zero

Observed as zero on all three units even at 100 % setpoint with real output.
Do not build logic on it. Use the setpoint and `grid_active_power` instead.
Its scale is also unsettled: the document says 1 % per count, older YAML
configurations used 0.1.

### Derating mode 7 means "because you told me to"

Register 104 reports why the inverter is limiting itself. Mode 7 is our own
active power command, which is the normal state whenever the setpoint is below
100 %. Treating any non-zero derating as "cannot produce more" deadlocks the
controller after its first reduction.

Mode 1 ("PV") is still ambiguous: it may mean high PV voltage or simply not
enough sun. It is currently treated as blocking. If an inverter reporting
derating 1 refuses to rise on a clear day, that is the explanation.

### Some inverters want line voltage in their protection registers

MID 40K reports 230 V phase voltages **and** 400 V line voltages, and expects
registers 52 and 53 written in line terms. Magnitude alone is not a safe test:
the detection is "does it populate input 50-52 above 100 V", with a fallback to
"a phase register reading above 300 V can only be a line voltage", and a per
inverter override (`voltage_convention: auto | phase | line`).

The adjustment is on by default and is a switch rather than a compile time
option. Leaving an inverter on its factory trip windows means it can disconnect
before the controller has any chance to reduce output, which is exactly the
fault 300 case; the windows written here come from the hub thresholds the
controller already works within, widened by `inverter_protection_margin`.

It can still be turned off per inverter, and there is a real reason to: writing
these registers wrong can stop a unit connecting, or stop it disconnecting when
it should.

### The unit's own protection is the limit, not guessed hub thresholds

Holding 52/53 used to be widened to the hub thresholds plus
`inverter_protection_margin` (%). That window was a guess, and it was not the
only protection on the unit: Protocol II v1.24 documents trip stages 2 and 3
(56/57, 60/61), a reconnect window (64/65) and a 10 minute mean limit (80), all
read with the first holding group and all left at their factory values. On the
fleet (2026-11-25) a MID 40K reads trip 278.8..458.1 V, reconnect
338.6..438.2 V and 10 min 438.2 V (line terms: 253 V per phase), the MIN
TL-XH units 161.0..264.5 V, reconnect 180/195.5..280 V and 10 min 253 V. The
hub's line limit of 450 V let the controller run a MID 40K straight into its
reconnect and 10 minute limits.

Now `parse_factory_protection_()` reads them at identification and:

- 52/53 are set to the tighter of stages 2/3 instead of being widened.
- The controller judges each inverter against its own limits less
  `inverter_voltage_margin` (phase volts, times sqrt(3) for a line convention
  unit): the instantaneous peak against the trip level, and a 10 minute mean
  (ten one minute buckets of the same peak) against the 10 minute limit.
  `voltage_headroom()` returns the tighter of the two; models with nothing in
  56..61 fall back to the hub thresholds.
- Q(V) (holding 89 = 6) is enabled when the factory curve 93..96 is set.

The margin took the stored slot of the old percentage, so the hub prefs keep
their layout; a stored value above `INVERTER_V_MARGIN_MAX` can only be the old
percentage and is reset to the configured default.

**Fault 300 that outlives its cause.** With the grid back inside the reconnect
window (less the margin) on every phase and the 10 minute mean under its limit
for 10 s, `supervise_ac_fault_()` writes holding 610 bit 1 ("clear the faults
that need a power cycle"), then switches the unit off and back on to whatever
holding 0 held at identification. Never for a unit that was found off or whose
on switch is off. The MID 40K rejects 610 with exception 1, and on
2026-11-25 three power cycles did not clear its fault 300 either, with
416..421 V line and 247..251 V per phase - well inside every documented window.
So the restarts are capped at two per fault episode (holding 0 may be EEPROM
backed). What keeps it latched is still unknown; a 28 V spread between phases
(L1 ~246, L3 ~218) and fault subcode 7 (input 107) are the leads.

### Holding 2 controls whether settings survive a power cycle

It decides whether registers 3, 4, 5 and 99 are remembered. Clearing it has two
benefits: the frequent power rate writes never reach the EEPROM, and if the
controller stops running the inverter comes back unrestricted instead of stuck
at whatever limit was last applied. It is on by default and clears holding 2
during identification whenever it is found set - the controller rewrites the
power rate every few seconds, and letting those reach the EEPROM would wear it
out. Now a switch rather than a compile time option.

### Holding 0 is a command register, not a state

1 and 0 start and stop the inverter, 3 and 2 do the same for the BDC. That is
why it appears twice in `REGISTER_SWITCHES` with different value pairs.

### Time windows must be written atomically, and must not overlap

Grid First and Battery First periods are only accepted when all three periods
and their enable flags arrive together, as one function 0x10 write. The blocks
are contiguous: 1080-1088 and 1100-1108. Windows may wrap past midnight; an
earlier belief that they may not was tested and disproved — the inverters ship
with 23:00-06:59 configured.

The firmware also rejects an enabled Grid First period that overlaps an enabled
Battery First one. That is checked before writing, with the wrapped windows
split at midnight into up to two same day segments before comparing, so the
user gets a readable message instead of a bare Modbus exception.

### Address ranges differ by vendor, and the standard is stricter than both

Modbus over Serial Line V1.02 reserves 248-255 and defines 1-247 for slaves,
with 0 as broadcast. The reservation is a specification decision, not a
technical limit - the address field is a full byte. Growatt allows up to 254,
Eastron specifies 1-247 across the whole SDM family, and plenty of vendors use
the reserved range anyway, 255 being a common commissioning wildcard.

So the limits are per device type rather than one number: inverters accept
0-254, meters 0-247. Capping meters at 254 would only let someone enter an
address no Eastron can be set to. Worth remembering if a unit ever turns up
answering nowhere: it may have shipped on 255, which nothing here can reach.

### There is no model name over Modbus

Identity is the device type code (holding 43) plus the serial number (holding
23-27). The strings that exist are manufacturer and firmware, not model. Do not
build a model table; there is nothing reliable to key it on.

### Smaller ones worth knowing

- Holding 45 holds the **full year** (2026), not an offset from 2000.
- The UPS frequency register (input 1067) reads 0 while the UPS output is idle.
  That is not a frequency of zero, so it is published as NaN and the sensor
  goes unavailable instead of plotting a drop to zero.
- Status codes 0-3 come from the document; 4-12 were established by watching
  storage units in the field. Codes 7, 8 and 9 all mean "running off grid".
- The document contradicts itself on battery type: the writable register (1048)
  and the input register that reports it do not agree. The select labels follow
  the writable register, because that is the one being written.

## The meter side

All Eastron SDM meters and their clones share one input register map — which is
exactly why they are drop in replacements for each other, and exactly why the
map cannot tell models apart. What actually differs is the phase count, and
that is detectable: count phase voltages above 50 V, two or more means three
phase. The model select is therefore an override, not a lookup; picking one
fixes the phase count, `Auto` hands it back to detection.

Values are IEEE754 floats, big endian, function 0x04.

The reads are split the same way as the inverters': a fast block (input 0-53,
about 126 ms at 9600 baud) carrying the per phase values and total active
power, and a slow block (54-79) with the totals, frequency and energy counters.
Two further blocks cost a transaction each and are **only requested when at
least one of their sensors is declared in YAML**: line to line voltages at
0x00C8 (three phase only) and total energies at 0x0156.

The identification block at holding 0xFC00-0xFC03 is read, logged and shown raw.
No documented mapping was available, so nothing is inferred from it.

## One bus or two

`modbus_id` on its own keeps everything on one bus, exactly as before.
`inverters_modbus_id` and `meters_modbus_id` split them, and either can be given
alone with the other falling back to `modbus_id`. Any single device can override
its type's bus with its own `modbus_id`.

Splitting is worth it because the meter feeds every control cycle while the
inverters are read on a slower schedule, and because a mute device stalls the
whole bus for the duration of its timeouts - which was observed making a silent
meter slow down healthy inverters. Two buses also let a meter and an inverter
share an address without conflict, which simplifies commissioning.

What it costs: a second transceiver and UART, and the loss of a property that
comes free with one bus - a single broken cable stops everything and is obvious,
whereas half a system can run for days unnoticed.

## Commissioning and the address tools

There is a bus level address changer - a button, a "from" and a "to" number, and
a status text sensor - deliberately unrelated to the devices declared in the
configuration. Its whole purpose is the unit that is not in the configuration
yet, or one sitting on an address that clashes.

`GrowattAddressTool` is a `ModbusClientDevice` in its own right, registered at
address 0. Being the broadcast address, 0 never matches an incoming frame, so it
stays inert until it points itself at a real address and returns to 0 when
finished. There is one instance per bus, because a `ModbusClientDevice` belongs
to exactly one bus and a hub spanning two of them cannot be the tool itself.

The two families differ in three ways at once, which is why the profile is
configured rather than assumed: Growatt keeps its address as a plain integer at
holding 30 and takes function 6, while Eastron keeps it as a float32 across
holding 20-21, accepts only function 16, and rejects any request for an odd
number of registers. The probe reads two registers for that last reason.

Before writing, the target address is probed with function 3 at register 0,
about the most universal question there is: a device that implements it answers
with data, one that does not answers with an exception, and either way it has
revealed itself. An exception therefore counts as "occupied", not as failure.
Silence is only accepted as proof the address is free after three attempts,
because one lost frame would fake it.

The write itself is not verified. A missing echo is reported as FAILED because
that is what can be proven, but it is genuinely ambiguous: a unit that adopts
the new address before replying answers from an address nobody was listening
on. Check both before concluding anything.

The tool cannot fix the case that most often creates the need for it. Two units
sharing a factory default address cannot be told apart, so neither can be
addressed individually. The only way out is one device on the bus at a time.

## Persistence

Three structures, one per class, each under its own key: `growatt_hub_settings`
holds the thresholds and the offline action, `growatt_slot_N` the address, phase
and string overrides, wiring, safe rate, configured nameplate and charge
priority SOC, and
`growatt_meter_N` the address
and model. The battery absorber adds `growatt_absorber_settings` and one
`growatt_absorber_unit` + slot record: what a unit was set to before it was
engaged, synced to flash before the first register is touched so that a reboot
in the middle can still be undone. Nothing else is stored.

Every one of them starts with a version byte and ends with reserved space, and
that is not decoration. ESPHome keys a preference by type, so changing `sizeof`
makes `load()` fail wholesale - not "the new field takes its default" but "every
stored value is lost, including the addresses, which no longer have a YAML
fallback". Adding a field therefore means spending reserved bytes, never
extending the structure. The version byte covers the other case: a field whose
size is unchanged but whose meaning is not. Bump `PREFS_VERSION` then, and every
device falls back to its configured defaults with a warning rather than
misreading old data.

An earlier version of this component bolted new settings on as separate
preference keys precisely to dodge the size problem. That works, but it scatters
one device's state across several keys and the reason is invisible at the call
site. The reserved block is the same idea made explicit.

Reserved space alone is not enough, though, and the hub settings show why. A
setting added out of the reserved block reads back as zero from a store written
before it existed, and a restore loop that copies every slot cannot tell that
zero from a deliberate one: it overwrites the configured default and disables
the new setting on every boot from then on. `GrowattHubPrefs` therefore carries
a `written` bitmask saying which slots the writing firmware knew about, and the
restore skips the rest. A store with an all zero mask predates the mask itself
and falls back to a heuristic for one boot: a stored zero where the configured
default is non zero is an absent setting, not a chosen value.

## Configuration that lives in entities, not YAML

Almost all tuning is a runtime entity now, not a compile time option. The
reasoning is the same one that produced the register dump button: the loop of
guess a value, flash, watch, guess again is slow enough that it discourages
tuning at all, and a controller nobody tunes is worse than one with an awkward
setting. YAML supplies the starting point; flash wins after that.

On the hub that is the whole of `settings:` - thresholds, gains, steps,
intervals, timeouts, margins. The mechanism was already there for the voltage
and SOC thresholds; the tunables just joined the same table, which is why they
persist and publish without any new code. The one wrinkle is that the
thresholds are read out of `values_` where they are used, while the tunables are
held in members the control path reads every pass, so `apply_setting_()` pushes
a change into the member. `update_interval` needs more than that: a
`PollingComponent` will not notice a new interval, so the poller is stopped,
retimed and started again.

Per inverter: min and max power rate, safe rate, nameplate, charge priority SOC,
both poll intervals, voltage
convention, automatic protection limits, EEPROM setting memory. Per meter: both
poll intervals.

The poll intervals cost something to get right. `update_interval` is ESPHome's
own key, added by `polling_component_schema`, so an entity by that name would
silently replace it - the first attempt worked around that by calling the entity
`update_interval_number`, which left two keys for one setting and confused more
than it helped. The schemas now extend `COMPONENT_SCHEMA` instead and set the
interval from a constant in `to_code`, which frees the name for the entity.
Changing it needs `stop_poller()` / `set_update_interval()` / `start_poller()`;
a `PollingComponent` will not notice on its own. Changing a bound applies it immediately if the current setpoint
falls outside it, because a bound that does not contain the setpoint is not a
bound. Changing the voltage convention or turning automatic protection on
clears `protection_applied_`, so the trip thresholds go out again in the new
terms rather than at the next identification.

Three things are exposed as entities rather than fixed values, and all three
are persisted in flash, which wins over anything the configuration says:

- **`address`**, per inverter and per meter. Required, and the only way to set
  one: there is no numeric fallback. A slot pointed at the wrong address cannot
  be reached at all, so leaving the only remedy in a rebuild was not tenable.
  New devices sit at 0, which every path reads as an empty slot and never puts
  on the bus.
- **`phase_count`** and **`pv_strings`**, the two capability overrides.
  Changing either restarts identification, because that is what re-derives
  everything that followed from the old answer.

The entities are republished whenever the underlying value changes, not only at
boot. An entity left showing a stale address is worse than no entity, because
it looks authoritative.

## Health, presence and probing

Inverters and meters use the same idea of "stalled" and "offline", pushed down
from the hub: online under 10 s, stalled under 20 s, offline beyond that. Not
because they share a bus - they may not - but because the question being asked
is the same one, and a second set of timeouts would be two things to tune where
one will do.

Total AC power is the one 32-bit quantity read as signed. Everything else in
this protocol is a magnitude - power to user and power to grid are separate
register pairs, so are charge and discharge, and the per phase Pac registers
carry Vac x Iac and stay positive even while the total is negative. Reading the
total as unsigned turned a night time draw of -31.0 W into 429496704 W, which
`revise_nameplate_()` then read as output far above the stated rating and
"corrected" a 6000 VA MIN to 60000 VA. That latch only clears on the next
identification, so a sign error in one register silently rewrote the model's
capacity and everything computed from it.

## On hold: making identification atomic

`begin_identification_()` clears `caps_` before a run starts, so for the length
of a re-identification the slot describes itself with configured defaults - this
is where "1p L1" for a three phase unit comes from. The proper fix is for
identification to build into a scratch copy and commit it on success.

It is deliberately not done, and the reasoning matters more than the decision.
The consumers that made it dangerous have each been closed at their own end:
`controllable_()` requires `ident_trusted()`, protection limits require it too,
and polling is suspended for the length of a run. What is left is cosmetic, and
a failed run now restores the last complete description instead of leaving
defaults, which removes the worst of that.

The cost, on the other hand, is real: `caps_` has around forty write sites and
is read from twenty, and it is not identification's alone - the live poll parser
updates the phase and string counts during normal operation. So the change is
not "identification writes elsewhere" but "identification builds a scratch while
the live parser keeps writing the published copy", with every identification
path reference moved to the scratch. A missed one reads stale values mid run and
does so silently.

Reconsider it when a new consumer of `caps_` appears that would need a guard of
its own. That is the signal the per consumer approach has stopped paying, and
until then each guard is cheaper and more verifiable than the refactor.

Grid protection limits are written only from an identification that succeeded.
An incomplete run still reaches `IDENT_DONE` - it has to, or the slot would
never be polled again - so `step_` was never the right test; `ident_trusted()`
is. On `CONV_AUTO` the phase/line decision is made by looking at measured
voltages, so it also waits for a live block: a slot with nothing measured looks
exactly like a phase convention unit, and would be written 253 V where a line
convention unit wants 438 V. Declining to write is the safe direction - the
inverter keeps what its installer left, which is a defensible setting where a
guessed one is not - and `protection_applied_` is cleared on every run, so a
later attempt that does succeed applies them with no extra bookkeeping.

Meters take their response timeout from the hub too, the same way and for the
same reason. On RS485 the mismatch ran the other way from the TCP case - the
hub's `send_wait_time` was the shorter of the two - which wastes the difference
on every failure rather than discarding good answers, but it is the same defect:
two watchdogs on one request and no rule saying which wins. Taking the verdict
from `on_no_response()` removes the disagreement by construction instead of by
keeping two numbers in step.

Meters follow the same health contract as the inverters, for the same reason. A
meter that has gone quiet for `device_offline_timeout` drops back to
identification rather than continuing to poll: the model and phase count decided
during identification are what size its poll blocks and what the hub's
aggregates assume, so resuming against a meter that may have been swapped or
re-addressed while it was away means deciding on stale premises. There is no
separate probe state because identification is the probe - it asks "are you
there" and "what are you" in one go, and a failed run already schedules its own
backoff. Identification never gives up; giving up would leave an unplugged meter
permanently unidentified with nothing to bring it back. The log quietens after
three attempts so an absent meter does not fill it forever.

Storage lives in one of two register families and never both. An SPH keeps it at
holding/input 1000, a TL-X/TL-XH at input 3125 and up, with presence flagged by
`BDC_OnOffState` at 3118 rather than by holding 183..185 - those read zero on a
TL-XH whatever is attached, which is why a MIN 6000TL-XH with a working ARK pack
identified as grid-tie. `caps_.storage_family` is decided once during
identification and then chooses every base address, so the parsers never test
the model. The probe at 3118 only runs when the 1000 block came back empty, and
an exception to it means "no such register on this model" rather than a failed
read - otherwise a grid tie unit would burn three identification passes on a
question it cannot parse.

A MIN TL-XH has no EPS terminal, so `has_ups` is false on that family and the
EPS block at 3145 is never polled - the registers exist in the protocol but read
dead on this hardware, and skipping them saves a round trip per cycle on the one
resource that is actually scarce. `caps_.has_ups_block()` is the test, not
`has_ups`: on an SPH the block exists whether or not the output is enabled, and
a disabled UPS still reports through it.

That test is a family test, though, and the family is wider than the hardware it
was written against. `has_ups_block()` returns true only for `STORAGE_SPH`, so
the EPS block is skipped on every TL-XH - correct for a MIN 6000TL-XH, wrong for
a MID TL3-XH, which does have an EPS terminal and would simply never publish it.
The fix is to test for the terminal instead of inferring it from the family, and
no register read has been shown to answer that question yet, which is why this
is recorded rather than coded.

The two families publish the same entity set. What differs is scale and order,
not meaning: pack voltage is 0.1 V at 1013 and 0.01 V at 3169, SOC sits beside
it on one family and two registers along on the other, and the UPS load and
power factor move by two because the TL-XH puts an EPS total before them. That
is why the battery blocks get separate parsers rather than a shared one with a
base offset - a shared body would need a family test on nearly every line, and
the failure mode of getting it wrong is a plausible-looking number rather than
an obvious one.

Coming up is a separate question from going quiet, and it has its own window.
`device_startup_grace` (60 s) governs a slot that has never answered, and it is
counted from the first request the bus actually accepted rather than from boot.
Boot is far too early a reference on `modbus_tcp`: association, DHCP and the
hub's own connect - not retried faster than `reconnect_interval` - all happen
before a frame can leave, and `try_send_()` will not queue one while the
transport reports itself blocked. Measured from uptime, the last slot in the
list was declared dead before it had been asked twice, and then sat out a full
`device_offline_probe_interval` for a fault that was never on the wire. Until
that first request goes out, no verdict is reached at all.

No verdict is not the same as "online", though, and for a while it was published
as one: a slot whose dongle never connected showed online in Home Assistant
indefinitely, because it was never asked and so never ran out of grace. That
window is its own state now, `INV_STARTING`, published as `connecting`. It is
scheduled like an online slot so identification keeps trying, but
`is_online()` is false, so the controller does not plan against a unit it has
never heard from.

It is also bounded. A slot the bus has not yet taken a frame for is timed from
the first time it tried to send, so a dongle that never connects goes offline
after the same grace as any other silent unit. That does not bring back the
uptime penalty above: such a slot's offline probe is armed at once rather than
a probe interval later, and waits for the transport, so its first frame still
goes out the moment one can. Once declared offline, a slot that has never
answered stays offline until it does - the probe's first frame does not reopen
the grace and pass for a unit coming back.

The controller stays out of the way while that is happening. `refresh_all_()`
skips slots that have not finished identifying - there is no setpoint in force
to reassert, and identification re-applies the rate itself when it completes -
and `controllable_()` (enabled, online, *and* identified) guards the increase
pass, the three phase takers accounting and the rebalance trade-down. Until
identification lands, `get_phases()` and `get_phase()` are configured defaults,
so an unread three phase unit reads as "1p L1" and would be planned against as
one. Reduction and protection paths are deliberately not guarded: cutting the
wrong unit costs production, declining to cut costs a trip.

Offline is not just a label. A model without storage simply shuts down when the
panels go dark, and each pointless query then costs more bus time in timeouts
than a whole valid cycle. So an offline inverter stops being polled and is
checked with a one register probe every 60 s instead. When it answers, it is
re-identified from scratch, because everything it was told may have been lost
across the power cycle — and that also re-applies the trip limits.

There is exactly one response timeout, and it is the hub's `send_wait_time`.
This component used to keep a second, shorter one of its own (1500 ms against a
2000 ms default), which meant it abandoned a request the hub was still waiting
on: the retry could not go out because the hub had not released the bus, and the
answer - routinely 1700-2000 ms on `modbus_tcp` - arrived to a slot that had
stopped listening and was discarded as a late transaction. Both watchdogs were
right about their own question and wrong about each other's. `on_no_response()`
and `on_not_sent()` are the hub telling us its verdict, and taking the verdict
from there removes the disagreement by construction rather than by tuning two
numbers to agree. What is left in `loop()` is a 15 s backstop for a terminal
callback that never arrives at all, which logs at ERROR because reaching it
means the hub broke its contract.

An identification run that *times out* is different from one that reads zeros.
Zeros are a definitive "not supported"; silence tells us nothing, and treating
the two alike would quietly downgrade a storage inverter to grid tie after one
lost frame. An incomplete run is retried up to three times, 60 s apart, and
then says so loudly rather than running on wrong assumptions.

Writes jump ahead of polls so a user action is not delayed by a cycle, and a
write that is never acknowledged is dropped with an error rather than retried
forever.

## The power controller

It runs on the hub's update tick (default 2 s) but only acts every
`step_interval` (default 6 s), so the effective cadence is the step interval
rounded up to a multiple of the update interval. `dump_config` prints the
figure it actually works out to.

Order of business in one cycle:

1. **Off grid** — the mains contactor input says the grid is gone. Export is
   impossible and the house needs everything, so every inverter goes to
   `offgrid_power_rate` (default 100 %).
2. **Meter offline** — while connected to the mains we can no longer tell
   whether we are exporting. What to do about that is a judgement the site
   owner has to make, so `meter_offline_action` offers three:

   - **Stop** puts everything to zero. Safe for an export limited site and the
     default, but a comms fault at midday throws away real production.
   - **Hold** keeps the last setpoints. Right where the site imports far more
     than it generates, since the previous setpoints could not have been
     exporting either. Wrong if load can vanish while the meter is away.
   - **Hold then reduce** holds for `meter_offline_hold`, then walks each
     inverter down by `min_step` per cycle to its own `safe_power_rate`. Most
     outages are brief, and a stepwise descent means little is lost if the
     meter returns mid-way.

   `safe_power_rate` is per inverter and editable. Raising it above what a unit
   is currently doing applies immediately, since the point of raising it is to
   get production back; lowering it does not, because that would cut output
   while the meter is healthy.
3. **Meter stalled** — a few missed frames are not a reason to move anything.
   Hold.
4. **Above the contractual export cap** (`grid_export_limit`, 0 disables) —
   per phase trimming is the right shape for ordinary export, but a breach of a
   contractual limit is a different problem, and one inverter per cycle is far
   too slow. Every unit actually feeding the grid comes down by `max_step` at
   once.
5. **Stop exporting**, worst phase first. One inverter per phase per cycle. The
   inverter list is walked *backwards*, so the last declared unit is the first
   to give way. Two rounds per phase: single phase units wired to that phase
   first, three phase units only after, because trimming a three phase unit
   also cuts phases that may still be importing.
6. **One increase**, whichever inverter can absorb the most.
7. **Rebalance**, only if nothing above applied.

Two numbers do most of the work. `headroom_up_` asks how much more an inverter
could deliver: a three phase unit spreads evenly, so it is bound by the phase
with the least headroom and needs three times that to move one phase, while a
single phase unit only looks at the phase it feeds. `step_for_` turns watts
into a percentage step, `gain × |W| / nameplate × 100`, clamped between
`min_step` and `max_step`, falling back to `min_step` when the nameplate figure
was implausible.

**Every step is rounded to whole percent and floored at one.** The active power
register takes whole percent and `apply_power_rate()` rounds to it, so a step
below half a percent lands the inverter on the value it already had: the cycle
spends a write, changes nothing, and the next cycle sees the same state and
computes the same useless step. `min_step` is validated at one or more for the
same reason. If a system needs finer control than one percent of nameplate, the
answer is a longer `step_interval`, not a smaller step.

Three rules that came out of watching it misbehave:

- **Only units actually injecting can reduce an export.** A storage inverter
  charging its battery at full PV power reports 100 % commanded and sends
  nothing out; reducing it achieves nothing. The threshold is 50 W to the grid.
- **`can_produce_more` needs a source, not just headroom.** Without the
  daylight test the controller walks every grid tie inverter up to 100 %
  through the night, and they are all wide open at first light. A storage unit
  is exempt: it can keep supplying from the battery after dark, as long as its
  SOC is above the Grid First stop SOC.
- **Raising output raises voltage**, so an inverter on a phase already near the
  high limit is skipped rather than pushed further.
- **A battery below its charge priority SOC charges first.** Nothing in the
  increase pass used to know about batteries: it raised whichever unit could
  absorb the most, and storage units won that comparison on capability
  estimates ratcheted up to their nameplate, while a grid tie unit without an
  estimate was only ever a probe. So batteries at 12 % sat at 60-80 % rate at
  midday covering the import, and every watt they added came out of their own
  charge. Now, per inverter and 50 % by default, a unit below
  `charge_priority_soc` with sun on the panels ranks after every other
  candidate, probes included, and is raised only by its PV surplus - PV in,
  times 0.95 for conversion, minus AC out, which on a storage unit is the power
  flowing into the battery, measured rather than estimated. Past that it would
  discharge. The bound is on the setpoint as well as on output: a unit allowed
  3540 W and delivering 1207 W is not held back by us, and if its PV is below
  that allowance, raising it further can only authorise the battery. So the
  room is what PV alone could deliver minus what the setpoint already allows,
  and the step is capped at that room in percent of nameplate, whatever the
  gain. After dark the rule stops applying, because the battery is then
  all the unit has and holding it back only moves the evening's load onto the
  grid.

  It is stored as the SOC plus one, because a slot store written before the
  field existed reads zero there, and zero has to mean "take the default" rather
  than "disabled". It does not bring the storage units down on its own: that is
  the hand-over trade still to be built, modelled on the rebalance pass and
  bounded by what the units without a battery can prove they can absorb.

Rebalancing is the last resort and runs after the increase pass on purpose.
When nothing can be raised, it is usually a three phase unit pinned by whichever
phase has the least headroom — and single phase inverters loading the quieter
phases are what keeps that headroom small. Giving up some of their output buys
three times as much from a three phase unit. Every phase meaningfully below the
busiest one is treated, because two lightly loaded phases block just as
effectively as one, and it only proceeds if some three phase unit is actually
able to take up the slack.

**Grid voltage is watched from both ends.** The meter is the grid reference,
but it is not the first to see a rise: the drop across the AC cabling means an
inverter measures more at its own terminals than the meter does, and it is the
inverter that trips at fault 300. So increases are blocked when either source
is over the limit, each compared against the threshold in its own convention -
`reports_line_voltage()` already resolves that for the protection registers and
is reused here.

Blocking is not enough on its own, though. If the setpoint is already high when
the voltage climbs, refusing to raise it further leaves the unit sitting exactly
where it is until the hardware trips. So when the meter is over the limit and no
inverter is, every active unit gives up one `min_step`. That case means the rise
is at the point of connection with no single unit to blame. It is deliberately
gentle, because voltage responds to the whole neighbourhood and cutting hard
would throw away production for a problem that may not be ours.

Note what this does *not* cover: when an inverter reports over voltage, nothing
is reduced, only blocked. See "Started but not built".

Two safety behaviours worth keeping. A reboot puts everything to zero, so a
restart never leaves the inverters running unsupervised at whatever they had
before we lost track of them. That is the only place production is reset on our
own initiative: once running, the setpoint belongs to the controller, and a
device returning from a comms outage keeps what it had rather than starting
over. There was a configurable startup rate here; it was removed because any
value other than zero defeats the point, and the controller reaches a sensible
level within a few cycles anyway.

The current setpoint is also rewritten every `refresh_interval` (default 60 s),
and that rewrite is deliberately unconditional: not "if it changed", and not "if
the inverter is online".

The reason is a failure mode that is otherwise invisible. `apply_power_rate()`
updates `power_percent_` when it queues the write, so a write that is never
acknowledged leaves the controller believing a setpoint is in force that the
inverter never received - and nothing in the normal flow ever revisits it. An
inverter that dropped off the bus while producing is the same divergence from
the other side: it keeps running at whatever it last heard. Neither shows up in
the log, because from the controller's point of view everything is fine.

Rewriting everything on a timer costs one small write per inverter per interval,
and on a unit that really is gone it costs that write's retries in bus time
before it is dropped. That is the price of not diverging silently.

Identification does the same thing at the moment it matters most: a unit that
has just come back has power cycled, and with holding 2 cleared it has forgotten
register 3 - so it is running unrestricted while we believe otherwise. The
setpoint is reasserted as soon as identification succeeds rather than waiting
out the refresh interval.

Setting `min_power_rate` and `max_power_rate` to the same value takes an
inverter out of automatic control without removing it from the configuration.

### The battery absorber

A three phase unit without a battery stops at the phase with the least import.
`growatt_absorber` makes room there by charging the battery of a single phase
TL-XH on that phase from the grid. It never raises the throttled unit itself;
the normal increase pass fills the room. Every short phase needs a battery that
can still take more, or nothing new is engaged, and the other phases never open
further than the tightest phase nobody can help. The same mechanism takes an
export that no reduction can remove.

It only works inside a battery first window and never writes one. The windows
are set from outside (battery first from sunrise to sunset, grid first at
night). Inside them the panels already charge the battery first, and the
absorber moves two registers only: AC charge and the battery first charge rate.
With nothing to absorb, a unit sits at its own settings, meant to be 100 % with
AC charge off. The window is known from the unit's own window registers and the
`time_id` clock, less `window_margin` at both ends; without a valid clock
nothing is engaged.

Three modes: `Off` (default), `Monitor` (logs decisions, writes nothing) and
`Active`. The voltage cuts, the meter offline handling and off grid mode never
wait for it; only the export cut does, within `export_tolerance` and
`export_time`, and only while a battery on that phase can still draw more.

Releasing lowers the charge rate by `release_step` every 8 s, or every
`step_interval` while that phase exports, then switches AC charge off, then
restores the saved rate. After a reboot in the middle it does the same from the
rate it reads back. Off grid skips the steps.

In every mode, `Off` included, the hub leaves alone the setpoint of a TL-XH that
sends nothing out under battery first (`holds()`): it has nothing to act on there, and raised
probe by probe it would be wide open when the grid first window starts.

Measured on a MIN 6000TL-XH, 2026-12-26 and 27, and the reason it works this way:

- AC charge (3049) has no effect while a grid first window is active, at charge
  rates from 10 to 60 %. Under a battery first window it charges from the grid,
  but only above what PV already gives: nothing at 10 %, about 240 W at 15 %.
- The charge rate (3047) limits PV and grid charging together, about 50 W per
  percent, and the unit follows within 5 s. 100 % would be about 5 kW
  (extrapolated). Under battery first, PV above the charge rate is not lost, it
  leaves on the AC side; the rate is kept above PV so own sun goes first.
- An active power rate of 2..9 % does not limit AC charging.
- Cutting the charging at once exported 300 to 940 W for some seconds.

Not measured: high PV, a nearly full battery, more than one unit at a time.
Whether these writes wear an EEPROM, and whether holding 2 covers 3036..3059,
is not known; the status text counts them.

## Hub thresholds

Every limit is written down once, in the hub, persisted to flash, and exposed as
an editable number: phase and line voltage windows, UPS instantaneous and
average load, battery SOC minimum and maximum, and the export cap. The derived
binary sensors (`grid_over_voltage`, `ups_overloaded`, `battery_below_min`, ...)
let the YAML side consume the resulting condition without repeating the number
anywhere.

Grid voltage is judged from the reference meter rather than from each inverter:
the readings differ by a few volts between units, and the meter is the one
consistent source.

The same thresholds, widened by `inverter_protection_margin` (default 10 %),
are what gets written into each inverter's own trip registers, so there is room
to react before the hardware disconnects and locks us out for minutes.

## Fleet totals

Four optional hub sensors sum across the inverter slots: `installed_capacity`,
`total_capacity`, `total_capability` and `total_power`. Each slot's contribution
is a property of the inverter (`rated_capacity()`, `installed_capacity()`,
`effective_capability()`, `contributed_power()`), so the arithmetic lives in one
place, and none of them returns NaN - the sums stay defined however mixed the
fleet is.

- **`installed_capacity`** - nameplate × the configured rate ceiling, counted
  whatever the unit's health. What is bolted to the roof and allowed to run. It
  moves only when the ceiling is re-configured or a nameplate is revised.
- **`total_capacity`** - the same figure, but only for units still counted as
  present. The difference between the two is capacity lost to units that have
  dropped out, which is the most useful line on a graph in the set.
- **`total_capability`** - what the live fleet looks able to deliver now.
- **`total_power`** - what it is injecting now.

Two guards apply to every contribution: a slot at address 0 counts nothing, and
a slot whose nameplate never validated counts zero rather than counting a
nonsense figure at face value. If an `installed_capacity` comes out lower than
expected, the second one is where to look.

A configured `nameplate_power` stands in until the unit reports its own, which
is what lets a unit that has never answered count in `installed_capacity`. The
reported figure replaces it the moment a usable one arrives, entity and flash
included, and while it is in force the entity refuses edits: the inverter is the
authority on its own rating, and a typed figure is only a placeholder for it.
An implausible reading does not wipe a configured figure, and
`revise_nameplate_()` never touches one - only a reported figure can be in the
wrong unit. It sits in two of the slot's reserved bytes, where a store written
before it existed reads zero, which is exactly "unset", so no version bump and
no `written` mask were needed.

**Capability is an estimate with a lifetime, not a property.** It can only be
inferred while our own rate limit is what the unit is pressing against
(`rate_binding_` in `update_capability_()`); at 100 % and unconstrained there is
nothing to infer, and the old estimate expires after `cap_window_ms_`. So
`effective_capability()` falls back to current output when no estimate exists -
at full rate that is the capability actually observable - and to zero only when
the unit contributes nothing at all. Expect `total_capability` to sit level with
`total_power` on a sunny, unconstrained day; the two separate as soon as the
controller starts limiting, and the gap between them is the headroom.

**A unit that goes quiet keeps its last figures until it is declared offline**,
reusing the health machine's own window rather than adding a parameter. `STALLED`
still contributes; `OFFLINE` and `STARTING` contribute nothing. A slot still
connecting has never answered, so it is not present yet. Without that cutoff a unit
that died at 1000 W would keep adding 1000 W forever, and the totals would stay
inflated exactly when you are looking at them to find out what dropped.

The totals are published before `update_aggregates_()` takes its meter health
early return. Losing the meter stops the control loop, but production continues
and is still worth reporting - otherwise the sensors would vanish during the
very fault that sends you looking at them.

## Design principles worth keeping

**Detect from data, not from declarations.** Applies to inverter capabilities,
meter phase count, voltage convention, and whether the per phase power
registers mean anything. It is the only thing that survived contact with three
different families. Each of these was first written as "the SPH does X" and
each had to be rewritten the moment a fourth unit turned up.

**A missing answer is not a negative answer.** An identification step that
times out must not silently downgrade capabilities.

**Import and export are summed separately across phases.** With no netting at
the meter, +500 W on L1 and -300 W on L2 is billed as 500 W drawn and 300 W
given away, not 200 W net. Averaging or netting them first hides exactly the
condition the controller exists to prevent.

**Asymmetry where the costs are asymmetric.** Stopping export is urgent and
gets a higher gain; raising production is cautious because overshooting costs
money. Increases walk the inverter list forwards, decreases walk it backwards.

**Compare opportunities rather than applying fixed preferences.** The single
versus three phase choice for an increase is settled by asking which inverter
can absorb more power, which handles both balanced and lopsided imports without
a tuning constant.

**Hardware constants belong in configuration.** Battery module voltage and
capacity, protection margins, gains. The defaults match the development
hardware but nothing assumes them.

**Plausibility guards on anything used for arithmetic.** Nameplate power, TP,
and the meter phase count are all checked before anything is derived from them.

**A conclusion drawn from one sample is a guess.** Several of the detections
here look at conditions that a healthy inverter can imitate for a moment —
zero power with current flowing, no PV voltage, a phase reading nothing. Where
the mistake would be latched, the evidence is required to repeat before it is
believed, and the threshold that decides "there is enough signal to judge at
all" is configurable rather than a constant someone has to recompile.

**Cost bus time only for what is asked for.** The meter's line and energy
blocks, and every storage block on the inverters, are skipped entirely when
nothing needs them. That is the concrete payoff of capability detection.

## The modbus base class

The three device classes derive from `modbus::ModbusClientDevice`. They used to
derive from the deprecated `ModbusDevice` shim; that migration is done, and the
notes below are what it left behind.

Responses arrive through three overrides. `on_read_registers(EntityType,
start_address, span<const uint16_t>, ResponseStatus)` handles reads - the shared
base of the holding and input variants, deliberately, because the identification
sequences interleave both tables and splitting it would put two doors on one
state machine. `on_write_single_register()` and `on_write_multiple_registers()`
handle write acknowledgements. Success and exception both arrive at the same
callback, with the outcome in `status`.

That split is load bearing. A rejected write can no longer fall through into the
identification state machine, because write responses have nowhere else to go.
The old code prevented that by checking `writing_` before anything else in the
error handler - correct, but only as long as nobody reordered it.

**`on_custom_response()` must stay overridden.** The dispatcher validates that a
response's length matches what was asked for; anything that does not conform is
diverted there rather than delivered short. The default implementation only
logs, so without the override the device would sit in `waiting_` until its own
timeout. Both device classes treat it as an unusable reply and advance, which is
what the old size guards did.

**The read/write helpers return `bool`.** `false` means the request was refused
at the door and no callback will ever follow, so `waiting_` must not be set.
Every send path routes its outcome through `queued_()`, which mirrors the
timeout recovery in `loop()` case for case, including the ordering - a write is
abandoned only after the retry budget, exactly as a timed out one is. This is
close to unreachable, since `try_send_()` already gates on
`ready_for_immediate_send()`, but a silent stall is the failure hardest to read
from a log.

Registers arrive in host byte order. Every call site was already register
indexed, so only the helpers changed shape: `reg16(d, r)` is `d[r]`, `fp32` joins
two words high first, `ascii_from` takes two characters per word, and the size
guards count registers rather than bytes.

Not migrated, deliberately: `on_no_response()`, `on_sent()` and `on_not_sent()`
are available and would let the hub's queue own arbitration, retiring the
component's own watchdog, the `ready_for_immediate_send()` gating and
`BUS_YIELD_MS`. The API moved without the timing so the commit stayed
verifiable. The gain is real - the log shows the hub giving up at ~870 ms while
the component waits out its own 1.5 s, so roughly 640 ms of dead bus per failed
block.

On the Python side all three classes are declared against
`modbus.ModbusClientDevice` and registered with
`register_modbus_client_device()`. Every bus reference uses
`cv.use_id(modbus.ModbusClient)`, not `modbus.Modbus`: the latter is the base
shared by the client and server hubs, so it would accept a `role: server` hub and
fail in C++ instead of in validation. `final_validate_modbus_device()` is not
used because it only inspects a single `modbus_id` key and cannot see the
split bus keys.

## Bus timing

At 9600 baud a byte is 1.04 ms and a response costs about
`(3 + 2 × registers + 2) × 1.04` ms.

Reads are split into a fast cycle carrying only what the controller needs and a
slow cycle for counters and diagnostics, on a separate slow interval (default
30 s). Both are editable per device at runtime. Fast blocks per inverter: input
0-56, input 101-105, plus input 1009-1014 and 1067-1081 on storage units.

The figures below describe one bus. Splitting the meter onto its own removes it
from this budget entirely, which is most of the point: it is polled far more
often than the inverters and it is the one reading the controller cannot work
without. Each bus also gets its own `send_wait_time` and `turnaround_time`, so
the meter no longer has to wait out settings chosen for the slowest inverter.

`turnaround_time` in the modbus component applies to every transaction
regardless of size and dominates the budget. Four devices at 450 ms saturate
the bus; 50 ms is comfortable and still an order of magnitude above the 3.5
character silence the standard requires.

`BUS_YIELD_MS` (15 ms, matched in the meter) is a short pause a device takes
after its own transaction. Without it, the component registered first would
chain its blocks back to back and starve the others, because ESPHome runs
`loop()` in registration order. It costs nothing on a bus with one device, so it
is not conditional on how the buses are split.

The response timeout is 1.5 s with two retries, per the document's note that
commands should be at least 850 ms apart.

## How to extend

### Adding a sensor

1. Add the member and a `GI_SETTER` line in `growatt_inverter.h`.
2. Publish it from the parse function for whichever block contains its
   register.
3. Add one row to `SENSORS` in `__init__.py`: key, setter, unit, decimals,
   device class, state class.

If the register is outside every block currently read, extend a block rather
than adding a transaction. Check the bus budget first.

### Adding a hub sensor derived from the slots

1. Add the member and setter in `growatt_master.h`.
2. Make the per slot contribution an accessor on `GrowattInverter`, not an
   expression inside the loop, so the rule lives with the thing it describes and
   two callers cannot drift apart.
3. Sum it in `update_fleet_totals_()` and publish.
4. Add a `cv.Optional` entry to the hub schema and a row to the key/setter table
   in `to_code()`.

Decide explicitly what an offline slot contributes. `contributes()` is the
existing answer for "still counted as present"; bypass it only when the figure is
a static property of the hardware rather than a measurement.

### Adding an editable setting

1. Add an entry to `SettingField` in the header.
2. Add its address and engineering scale to `SETTING_ADDR` and `SETTING_SCALE`
   in the `.cpp`, in the same order.
3. Add a row to `SETTING_NUMBERS` in `__init__.py` with range, step and unit.
4. Mirror the new index in the enum block near the top of `__init__.py`.

Initial values are picked up automatically: the parse functions loop over the
table and read anything whose address falls inside the block they just
received.

### Every switch needs `default_restore_mode="DISABLED"`

ESPHome's default is `RESTORE_DEFAULT_OFF`, which calls `write_state()` during
setup with whatever it restored. For an ordinary switch that is harmless. Here
it is not: a register backed switch would write that value straight into a live
inverter register at every boot, and `inverter_power` restored as off would shut
the unit down on each restart. The option switches would quietly overwrite the
value just loaded from flash.

None of these switches own their state. The inverter does, and it is read back
through `publish_reg_entities_()` or published from the slot preferences, so
there is nothing for ESPHome to restore in the first place.

### Adding a register backed switch or select

Use `GrowattRegisterSwitch` or `GrowattRegisterSelect`; they take an address
and write to it directly. Add a row to `REGISTER_SWITCHES` or pass the address
in `to_code`. Read back is automatic through `publish_reg_entities_()` for any
address inside any block that is read, not just the first holding group.

### Adding a hub threshold

Add to `HubSetting`, then one row to `HUB_SETTINGS` with its default, range and
unit. Persistence, publishing and the number entity follow from the table. If
it should also drive a condition, add the binary sensor to `HUB_BINARY_SENSORS`
and evaluate it in `update_conditions_()`.

### Adding an identification step

Add to `IdentStep`, send in `send_step_()` (routing the helper's return through
`queued_()`), parse in the `step_` switch of `on_read_registers()`, and chain it
in `advance_()`. Remember that a step which fails marks the whole run incomplete
and triggers a retry.

## Testing method that worked

**Use a bench inverter, not the production bus.** The USB port that the
ShineWiFi dongle plugs into is a plain TTL serial port speaking the same Modbus
at 115200 baud, on the inverter's own configured address. One ESP32 and four
wires gives a bus with a single master and no contention, which makes every
problem attributable.

**Dump before guessing.** The `dump_registers` button sweeps holding and input
at 0, 1000 and 3000 in chunks of 25 and prints them in a format that pastes
into an issue. Several of the facts above came from reading a dump rather than
from the document.

**Let the log explain the decision.** Every control cycle prints what it read,
what each inverter could do and why the others were skipped — rate, bounds,
watts injected, derating with its meaning spelled out, headroom, and room to
grow. When behaviour looks wrong, the log usually already contains the answer.

**Change one thing.** Most wrong turns in this project came from changing
several files and then not knowing which change broke the build. When several
files change together, replace all of them.

## Still unverified

- What input 1090 on an SPH actually is. It is published as `battery_capacity`,
  raw and unitless since the kWh label came off, and reads 25.0 for a pack of
  seven ARK 2.5H modules - 17.5 kWh installed. It sits straight after the BMS
  group at 1086..1089, where the map continues with current and gauge figures,
  so the working theory is that it is a current and not an energy at all.
  Settling it takes one measurement: dump holding and input 1086..1096 on
  growatt02 with the register dump button and compare each word against what
  the BMS reports in ShinePhone - pack current and the gauge remaining and full
  charge figures are the ones to look for. If it turns out to be a current, map
  it as one and give it back a unit; if it is energy after all, `battery_energy`
  becomes a cross check rather than the only answer. Until then nothing should
  be derived from it, and installed energy comes from `battery_energy`.
- Where the TL-XH family keeps grid-first and battery-first control. The SPH
  addresses are read on those units and answer with zeros, so the entities are
  currently decorative.
- Which register says whether a TL-XH has an EPS terminal. Without one,
  `has_ups_block()` has to keep guessing from the family, which is right for a
  MIN and wrong for a MID TL3-XH.
- What input 3144 on a TL-XH actually reports. It is documented as the priority
  - load first, battery first, grid first - but not whether that is the mode in
  force at this instant or a configured default, and the two are worth very
  different amounts. If it tracks, it is a free acceptance test for every write
  into the settings block, which that block badly needs since the firmware
  swallows changes it will not make. The test is mechanical and worth writing as
  one: set a window that starts a minute from now, sample 3144 across the
  boundary, then flip the window's priority bits and sample again. Nothing reads
  the register until that has been done.
- The TL-XH BMS registers 3199..3220 (`bms_max_charge_current`,
  `bms_max_discharge_current`, `bms_derate_reason`, `bms_status`, the request
  flags and the protection, warning and fault words). Offsets and scales are
  from protocol II v1.24 only. Compare each against ShinePhone's BMS page for
  the same pack before drawing conclusions from them; in particular whether
  3219 tracks the charge power the pack actually accepts in the cold.
  Checked on 2026-12-15 (ShinePhone and dumps of growatt04/05): SOC 3215,
  voltage 3216, current 3217, status 3212, cycles 3221, health 3222, CV
  voltage 3223, minimum cell temperature 3193 and minimum cell voltage 3231
  match. 3218 is not a cell temperature (13..14 C above the coldest cell, now
  `bms_board_temperature`). ShinePhone's single "BmsMaxCurr" (5.0 A) equals
  3220, documented as the discharge limit, while 3219 read 2.5 A: the two may
  be swapped. Settle it by comparing the real charge current with both on a
  sunny day. Of 3191..3195 only 3193 (coldest) is identified; the hottest cell
  is still open.
- Whether derating mode 1 blocks legitimately or just means low sun.
- Whether the Storage family expects phase or line voltage in registers 52-53;
  it is currently forced to phase in the development configuration.
- The scale of input 101, and why it reads zero on every unit here.
- Whether the SPH exposes its per phase AC power anywhere else. The storage
  block has per phase figures for the UPS output but nothing equivalent for the
  grid side, so per phase production on that unit is currently unobtainable.
- The meaning of the meter identification block at holding 0xFC00-0xFC03. The
  raw words are logged rather than mapped, because no documented mapping was
  available.
- Whether Growatt firmware genuinely requires periodic setpoint refreshes. The
  component rewrites every 60 s as a precaution; registers 42, 304 and 307
  relate to communication loss handling and would settle the question.
- Whether the rebalancing gains are worth their complexity on a system whose
  single phase inverter is small relative to the three phase ones.
- Three of the four new modbus paths are untested in the field. The first run
  after the migration exercised only the normal read and write paths: no
  exception, no rejected write, no `on_custom_response()`, no refused request.
  The corrupt frames that did occur were dropped by the hub's parser before the
  dispatcher saw them.
- Frame corruption clusters on the longest reads. `0E:04:00:39:00:44` (68
  registers, a 141 byte frame) failed twice in a row while shorter reads to the
  same unit went through, and the same block succeeded on a later attempt. A
  length dependent, intermittent signature points at reflections or marginal
  termination rather than a faulty device - worth measuring before changing
  anything in software.

## Started but not built

**Making the capability estimate mean something on a PV limited unit.** This is
the open question behind every slow ramp, and two different changes have been
proposed for it. Neither is written.

The estimate is `grid_power * 100 / power_percent`, recorded only while the
ratio test says our setpoint is what the unit is hitting. Two fixes already
landed - the settle gate, so the reading is not taken mid ramp, and the
persistence fix that restored the ratio and the window to their configured
values - and between them the collapse seen in the September logs should be
gone. What they do not fix is the test itself. A single settled sample cannot
separate "our setpoint is holding it back" from "the panels are, and our
setpoint happens to sit just above what they give": both leave output near
`cap_ratio` times the implied limit. Simulated against a 6 kVA unit whose real
capability was 2300 W, held at 40 %, the estimate comes out at 5708 W with the
gate and without it alike.

The two candidates:

*A geometric probe.* Today a unit with no estimate is probed at `min_step`,
one percent per settle window, so testing whether it can produce at all takes
up to a hundred windows - fifty minutes at the default thirty seconds. Doubling
instead (1, 2, 4, 8...) reaches the same place in seven. It is cheap and it is
a palliative: it arrives at the top faster without ever knowing whether it was
allowed to. The cost of overshooting is one window of export, which the
reduction path catches, and reductions are always safe.

*A two point test.* Move the setpoint deliberately and watch whether output
follows in proportion. That is the only thing that distinguishes the two cases,
and it needs both samples settled, which is why the settle gate is a
prerequisite rather than an alternative. It is the real fix and the larger
change: it needs somewhere to hold the previous (rate, output) pair per slot,
a rule for when a pair is stale, and a decision about what to conclude when the
sun moves between the two samples - which is the failure mode that makes this
harder than it looks.

Which one, or both in that order, is unsettled and should be decided from a
clear day's log rather than from argument: if the two fixes already applied
have restored the ramp, the probe may not be worth its complexity at all.



**Battery charge rate as a controllable load.** When the property is importing
and no inverter can raise its output, the remaining lever is the storage unit's
charge rate: reducing it frees whatever the battery was absorbing, whether that
came from PV or from the grid. Raising it back when exporting soaks surplus up
instead of curtailing production, which is why the restore step has to run
before any curtailment.

Three things are unsettled. Whether it should be opt in per inverter or on by
default for any storage unit; whether the floor is fixed at 0 or configurable;
and, most importantly, whether writes to 1090 reach the EEPROM. Holding 2
protects only registers 3, 4, 5 and 99, so the charge rate probably does not
enjoy that protection - at controller cadence that would be roughly 600 flash
writes an hour, which destroys the part in weeks. The intended answer is a
separate, much slower interval for charge rate changes plus writing only on a
real change, but the premise needs checking on the bench first.

Also still unknown: what `grid_active_power` reports on an SPH drawing from the
grid. The export reduction step skips units injecting under 50 W, so the answer
decides whether a charging SPH is correctly passed over.

**Reducing when an inverter reports over voltage.** Today that case only blocks
increases. If the setpoint is already high the unit will trip at 300 anyway,
which is a real hole: a MID 40K was observed sitting in fault for over an hour,
and no restart cleared it - only removing the PV input, because the fault was
never in the inverter, it was the voltage it measured. Whether to reduce there
too, and whether that should be the offending unit alone or everything on its
phases, is unsettled.

**Handing bus arbitration to the hub.** Deferred from the `ModbusClientDevice`
migration so that commit changed the API without changing the timing. The pieces
are `on_no_response()`, `on_sent()` and `on_not_sent()`; adopting them retires
the component's own watchdog, the `ready_for_immediate_send()` gating and
`BUS_YIELD_MS`, all of which duplicate what the hub's queue does natively. See
the modbus base class section for the measured cost of not doing it.

**Meter model select as an entity.** The address moved out of YAML into an
entity on both device types; the meter's model override did not, and there is
no particular reason for the inconsistency beyond nobody having asked.

## Working with Claude on this

What made the process work:

- **Bring real logs.** A single control cycle at debug level answers more
  questions than any description of the symptom.
- **Say when something contradicts what was assumed.** Several bugs were found
  because an observation did not match the model, and following that up was
  faster than debugging around it.
- **Push back on design.** The proportional step, the "only reduce inverters
  that are injecting" rule and the phase priority ordering all came from the
  hardware owner disagreeing with a first proposal.
- **Ask why before accepting a mechanism.** The derating explanation led
  directly to finding a bug that would have deadlocked the controller.
