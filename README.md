# Battery Monitoring System

Live state-of-charge monitoring for warehouse stacker batteries — ESP32 sensor nodes on the packs, a 4" touch display on the shop floor, and a web dashboard anywhere.

**Built and deployed as a working pilot at Superior Laundry Equipment (New York)**, monitoring three electric stackers in daily use.

🔗 **[Live demo →](https://battery-monitoring-system-demo.netlify.app)** — the real dashboard, running on simulated data. No login, nothing to sign up for.
🔧 **Full write-up with build photos** — [Read it on Hackster.io](https://www.hackster.io/lnodari97/esp32-battery-monitoring-for-electric-forklifts-50eed6)

---

## The problem

A forklift battery that goes flat mid-shift stops the shift. A 625 Ah lead-acid pack costs thousands and dies years early if it is habitually undercharged or left sitting discharged. Neither failure announces itself: the only instrument on the truck is a row of LEDs that reads the terminal voltage, and terminal voltage is a poor guide to how much charge is actually left.

So the fleet was run on guesswork — "it felt slow this morning", "that one takes longer to charge than it used to". This system replaces the guess with a number.

![The dashboard's live fleet view](docs/dashboard-fleet.png)

---

## Why voltage alone is not enough

This is the core engineering problem, and it is worth stating plainly, because it drove most of the design.

A resting lead-acid pack's open-circuit voltage maps cleanly onto state of charge — 12.73 V per 12 V block is full, 12.10 V is half. That mapping is only valid at rest. Under load the voltage sags; under charge the pack reads the *charger's* voltage, not its own. A 36 V pack on a charger sits around 42 V from the first minute to the last, so a voltage-only gauge reports 100% for the entire four-hour charge — exactly when someone wants to know how much longer it needs.

The fix is to stop asking the voltage and start counting the charge:

1. Find the most recent moment the voltage *was* meaningful — an **anchor**. Either the pack had just finished charging (voltage above nominal × 1.19 with the current near zero → 100%), or it has been resting: under 1.5 A for at least 30 minutes clear of any real load, so the open-circuit table applies.
2. **Integrate the current forward from there** by the trapezoid rule, in both amp-hours and watt-hours.
3. If a gap longer than 70 minutes appears in the data, the node was offline and the charge through that gap is unknown — the integration stops rather than inventing it.
4. A node with no current clamp falls back to the voltage estimate and says so: every reading is tagged `coulomb` or `voltage`, so the UI never presents a guess as a measurement.

Measuring the current needed a clamp that could go on a live 36 V pack without breaking the circuit — a YHDC HSTS30 split-core Hall sensor, rated 500 A, clipped around the main cable:

![The split-core current clamp on a stacker battery](docs/current-sensor-on-battery.jpg)

The sensor outputs around a 2.5 V bias, which drifts with temperature and supply. Reading it single-ended would fold that drift straight into the measurement, so the ADS1115 reads it **differentially across the sensor's own Vout and Vref** (A2–A3). The bias cancels itself, and zero amps reads as zero.

---

## What it measures

| | |
|---|---|
| **Voltage** | pack terminal volts, 16-bit ADC through a divider, software-calibrated |
| **Current** | pack amps, signed — positive charging, negative discharging |
| **Capacity** | amp-hours remaining, by coulomb count from the last valid anchor |
| **Energy** | watt-hours remaining, integrated from instantaneous V × A |
| **State** | charging / charged / in use / low, with how long it has been that way |

![A single battery's detail view](docs/dashboard-detail.png)

Each battery opens into history at six windows (1 h to 72 h) and five resolutions (1 min to 1 h), with the charging periods shaded across both the voltage and current panes.

---

## The desk display

The dashboard is for anyone with a phone. The desk display is for the person standing in the warehouse who is not going to pull out a phone — a 4" ESP32 touch panel (E32R40T, 480×320) that sits on the desk and shows the whole fleet at a glance, with a tap for any battery's 12-hour history.

![The desk display showing all three stackers](docs/desk-display-home.jpg)

![The desk display's history view](docs/desk-display-detail.jpg)

It runs the same colour language as the web dashboard, updates itself over the air, and redraws only the pixels that changed — a full-panel repaint over SPI is visible as a flicker, and at a glance-device that flicker is the difference between "a tool" and "a gadget".

![The display board in its printed frame](docs/desk-display-board.jpg)

---

## Architecture

One node per battery, three of them — shown here in detail:

```mermaid
flowchart LR
    subgraph Pack["On the battery · ×3"]
        DIV["Resistive divider<br/>+ RC filter"]
        CLAMP["HSTS30 Hall clamp<br/>split-core, 500 A"]
        ADC["ADS1115<br/>16-bit I2C ADC"]
        ESP["ESP32 node<br/>1 Hz sampling, 60 s median,<br/>buffers 180 rows offline"]
        DIV --> ADC
        CLAMP --> ADC
        ADC --> ESP
    end

    subgraph Cloud["Supabase"]
        DB[("readings<br/>append-only")]
        CFG[("sensor_nodes<br/>calibration + pack config")]
        FN["battery_capacity()<br/>coulomb count from<br/>a rested anchor"]
        CRON["pg_cron<br/>hourly thinning,<br/>1 month retention"]
        DB --> FN
        CFG --> FN
        CRON --> DB
    end

    subgraph Clients["Read-only clients"]
        WEB["Web dashboard<br/>Netlify"]
        DESK["4in touch desk display<br/>ESP32"]
    end

    OTA["GitHub Releases<br/>firmware builds"]

    ESP -->|"HTTPS POST · ~1/min"| DB
    CFG -->|"re-calibrate<br/>without a reflash"| ESP
    OTA -.->|"pull OTA"| ESP
    FN --> WEB
    FN --> DESK
```

### How a reading gets made

Each node samples at 1 Hz locally but does **not** send at 1 Hz. Three nodes at one row a second is 7.8 million rows a month to describe three batteries that spend most of the day sitting still — almost none of it carrying any information. Sampling fast and reporting slowly is what keeps the history readable. Instead:

- the node keeps a rolling 60-sample window and sends the **median**, not the mean, so a motor drawing 200 A for two seconds does not drag the reported voltage down;
- it sends a **heartbeat** about once a minute when the pack is steady, and reports **immediately on a significant change** — a charger being plugged in should appear on the display now, not in fifty seconds;
- every send carries a few seconds of **jitter**, so three nodes that booted together do not stay in lockstep forever;
- if WiFi drops, readings are **buffered on the node** (180 rows) and backfilled with their original timestamps on reconnect, so an outage leaves a gap in the network, not in the history.

### Updating firmware without visiting the trucks

A stacker battery lives in a corner of a warehouse, and the desk display sits on a desk — neither is somewhere you want to carry a laptop and a USB cable to for a one-line fix. So the devices update themselves.

Pushing to the firmware folders triggers a GitHub Actions build, which compiles the sketch and publishes the `.bin` as a GitHub Release in a **second, deliberately public repository** — [`battery-monitoring-system-fw`](https://github.com/nlatsabidze-hw/battery-monitoring-system-fw). Each device holds that repository's name compiled in, polls the Releases API, compares the build number against its own, and pulls and flashes anything newer. Every device checks hourly. Every build the pipeline has ever produced is visible on that repository's [Releases page](https://github.com/nlatsabidze-hw/battery-monitoring-system-fw/releases) — the trucks are running firmware that got there this way.

The split is the point. A device has no credentials and cannot authenticate, so whatever it downloads from must be publicly readable — but that is no reason to publish the source. Only compiled binaries and a version file go to the public release repository; the source stays private. This repository is the curated, human-readable copy of that source.

### Keeping a month of history at a resolution worth having

An hourly `pg_cron` job collapses everything older than about four hours into **true hourly means** — the hour is averaged and the mean is written onto the surviving row, rather than one sample being picked to stand for sixty — and drops anything over a month old. Recent detail stays at full 1-minute resolution, because that is the part anyone actually looks at.

---

## Security

There is no login. Every client — three ESP32 nodes, a desk display, and any browser that opens the dashboard — holds the same Supabase publishable key, and that key is readable by anyone who views the page source. Pretending otherwise would be the real vulnerability, so the key is treated as public and the database is written so that a public key still cannot do any damage.

**Row Level Security decides which rows. Column grants decide which columns.** With a key everybody holds, the column grants are where the actual protection lives:

- **`readings` is append-only.** The public key has `SELECT` and `INSERT`, and nothing else — no `UPDATE`, no `DELETE`, no `TRUNCATE` (which RLS does not cover at all). A leaked key can add noise, which is visible and recoverable. It cannot rewrite or erase history, which would not be.
- **Calibration is not writable.** `sensor_nodes` is readable — the dashboard needs the pack configuration to draw anything — but `UPDATE` is granted on exactly four columns: `fw_version`, `booted_at`, `rssi`, `status_at`, the status a node reports about itself. The divider ratio, the calibration factor, the clamp's mV/A, the pack chemistry and the rated capacity are not grantable to the public role, so a leaked key cannot quietly skew every future measurement in a way nobody would notice for months.
- **Credentials never enter the repository.** WiFi and Supabase credentials live in a gitignored `secrets.h`, provisioned onto the node's NVS once and never compiled into a committed file. `secrets.example.h` is the template.
- **Firmware is distributed, not exposed.** A device cannot authenticate, so its update endpoint has to be publicly readable — but only the compiled `.bin` and a version file go there, in a separate repository. The source is not published by the OTA pipeline.

**Known gaps, stated honestly** — this is a pilot on an isolated warehouse network, and the following are open rather than solved:

- no per-device authentication: any holder of the key can post a reading claiming to be any node
- no dashboard login: anyone with the URL sees the fleet
- no TLS certificate pinning on the ESP32 clients
- OTA builds are published, not cryptographically signed

Each is tracked and none is hidden behind a claim the system does not meet.

---

## Hardware

**Sensor node** (one per battery)

| Part | Role |
|---|---|
| ESP32 dev board | WiFi, sampling, buffering, OTA |
| XL7015 buck, 8–80 V → 5 V | runs the node off the pack itself, no separate supply |
| ADS1115 | 16-bit I2C ADC — A0 single-ended for voltage, A2–A3 differential for current |
| Resistive divider + 0.1 µF RC | scales 24–36 V to the ADC range and filters it |
| YHDC HSTS30, 500 A split-core | clamps around the main cable without breaking the circuit |
| Inline fuse | on the tap off the pack |

![A node installed on a stacker battery, lid off](docs/node-installed-open.jpg)

*A node on the pack with its lid off. Everything above is inside that box.*

| ESP32 GPIO | Function |
|---|---|
| 21 | I²C SDA (ADS1115) |
| 22 | I²C SCL (ADS1115) |

ADS1115 `ADDR` tied to GND → address `0x48`.

**Desk display** — E32R40T, an ESP32 with a 4.0" 480×320 resistive touch LCD, driven through TFT_eSPI.

**Enclosures** — both are printed, and both are in [`hardware/`](hardware/) with renders and print notes: a vented, rib-sealed case for the nodes, and a wedge stand for the display so the screen tilts toward whoever is reading it. They were generated parametrically in Fusion from scripts rather than drawn by hand, which is what made a dozen fit iterations practical.

---

## Getting Started

**Database**
1. Create a Supabase project and enable the `pg_cron` extension.
2. Run `supabase/schema.sql` in the SQL editor.
3. Check the maths: `psql "$DATABASE_URL" -v ON_ERROR_STOP=1 -f supabase/schema_test.sql`. Twenty-one assertions cover the OCV table and its per-block scaling, charge and discharge integration, the 70-minute gap that must not be bridged, both anchor kinds, the volts-only fallback, the clamp at rated capacity, and the guards that refuse an impossible reading. It seeds its own packs in a transaction it rolls back, so it is safe against a live database.
4. Insert a row in `sensor_nodes` for each node: its MAC, the pack's nominal voltage, chemistry, rated capacity, and the divider ratio.

**Sensor node**
1. Copy `firmware/sensor-node/secrets.example.h` → `secrets.h` and fill in WiFi and the Supabase URL and publishable key.
2. Flash `provision.ino` once — it writes the credentials and the node's identity to NVS.
3. Flash `battery_node.ino`. Calibration is read from the database at boot and re-read every five minutes, so a node can be re-calibrated without being taken off the truck.

**Desk display**
1. Copy `firmware/desk-display/User_Setup.h` into your TFT_eSPI library folder (it carries the E32R40T pin map).
2. Flash `desk_display_4in.ino`.

**Dashboard**
1. Set `SUPABASE_URL` and `SUPABASE_KEY` at the top of `dashboard/index.html`.
2. Serve the file — it is a single self-contained page with no build step. Leave both constants empty and it runs in demo mode on simulated data, which is how the live demo above is deployed.

---

## Roadmap

- **Measured capacity, not rated capacity.** A full discharge-and-charge cycle under instrumentation gives each pack's *actual* amp-hours, which on a battery a few years old is well under the number on the label. That figure is what makes "this pack is dying" a measurement rather than an opinion.
- Per-device authentication, so a reading can be attributed as well as recorded.
- A login on the dashboard, and TLS pinning on the nodes.
- Alerting — notify before a pack is left discharged overnight, which is what actually kills them.

---

## Status

🔧 **Pilot** — running on three stackers in daily use since November 2026, with a month of continuous history and an architecture that scales by adding a row and a node.

---

_Built by [nlatsabidze-hw](https://github.com/nlatsabidze-hw)._
