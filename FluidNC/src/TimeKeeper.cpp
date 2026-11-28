// Copyright (c) 2026 - FluidNC
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
  TimeKeeper gives the firmware wall-clock time for features like the
  Still Sands quiet hours.

  Config:
    time:
      ntp: true              # sync over SNTP once WiFi (STA) is up
      server: pool.ntp.org
      tz: UTC0               # POSIX TZ string, e.g. ICT-7 or CET-1CEST,M3.5.0,M10.5.0/3
      rtc_i2c: 0             # optional DS3231 battery-backed RTC on i2c0 (-1 = none, default)

  Commands:
    $Time/Show               # current local time and sync state
    $Time/Set=<unix epoch>   # set the clock manually (AP mode / testing)
    $Time/RTC                # DS3231 status: time, oscillator-stopped flag (needs rtc_i2c)

  DS3231 (optional): with `rtc_i2c` set, the clock is restored from the chip at
  boot (if it holds a plausible time and its oscillator-stopped flag is clear)
  and written back whenever the clock is set (NTP, $Time/Set, /sand_time).  The
  chip always holds UTC; the timezone is applied separately.  This is what lets a
  standalone (AP-mode, no NTP) table keep quiet hours across a power cycle.
  Requires an `i2c0:` section (sda_pin / scl_pin); on the DLC32 V2.1 the SDA/SCL
  pads are gpio.0 / gpio.4.

  SNTP keeps retrying in the background, so starting it before the
  network is up is fine.  Consumers check validity with
  time(nullptr) > a 2023 epoch; the RTC starts at 1970 on power-up.
*/

#include "TimeKeeper.h"

#include "Config.h"
#include "Module.h"
#include "Settings.h"
#include "Machine/MachineConfig.h"
#include "Machine/I2CBus.h"
#include "Ds3231.h"
#include "Types.h"  // state_is, State

#include <esp_sntp.h>
#include <sys/time.h>
#include <atomic>
#include <ctime>
#include <cstdlib>
#include <cstring>
#include <string>

// Consumers treat the clock as "set" once it is past this epoch: the ESP32 RTC
// starts at 1970 on power-up, and NTP / $Time/Set jump it past 2023.
static constexpr time_t EPOCH_2023 = 1672531200;  // 2023-01-01 00:00:00 UTC

// Persisted runtime TZ override ($Time/Zone), shared with the Clock:: API.
// Non-empty wins over the config `time: tz:`.
static StringSetting* s_tz_setting = nullptr;
static std::string    s_config_tz  = "UTC0";

// A tz pushed while the machine is running can't be persisted immediately
// (Setting writes are idle-gated -- no flash writes during motion), so it is
// applied to the environment right away and parked here; TimePersist::poll()
// writes it to NVS on the return to idle.  The buffer is written by the web
// task and read by the polling task: writer fills the buffer before raising
// the flag, reader copies it out before clearing.
static char              s_pending_tz[65] = "";
static std::atomic<bool> s_tz_pending { false };

// ---- Optional DS3231 RTC (see header comment) ----
// Non-null once `time: rtc_i2c:` names a configured i2c bus.  Kept non-null even if
// the chip did not answer at boot, so a later clock set can still try to write it.
static Machine::I2CBus* s_rtc = nullptr;

static bool rtcRead(uint8_t reg, uint8_t* buf, size_t n) {
    if (!s_rtc) {
        return false;
    }
    // Set the register pointer, then read.  The DS3231 keeps the pointer across
    // the STOP between the two transactions.
    if (s_rtc->write(Ds3231::I2C_ADDRESS, &reg, 1) != 1) {
        return false;
    }
    return s_rtc->read(Ds3231::I2C_ADDRESS, buf, n) == static_cast<int>(n);
}

static bool rtcWrite(uint8_t reg, const uint8_t* buf, size_t n) {
    if (!s_rtc || n > Ds3231::TIME_REGS) {
        return false;
    }
    uint8_t out[1 + Ds3231::TIME_REGS];
    out[0] = reg;
    memcpy(out + 1, buf, n);
    return s_rtc->write(Ds3231::I2C_ADDRESS, out, n + 1) == static_cast<int>(n + 1);
}

// Write a UTC epoch to the chip and clear its oscillator-stopped flag (the time is
// valid again).  No-op when no RTC is configured.  Safe from any task: the IDF I2C
// driver serializes bus access.
static void rtcStore(time_t t) {
    if (!s_rtc) {
        return;
    }
    uint8_t regs[Ds3231::TIME_REGS];
    if (!Ds3231::encode(t, regs)) {
        log_warn("time: epoch " << static_cast<long long>(t) << " outside the DS3231 range (2000-2099), RTC not updated");
        return;
    }
    if (!rtcWrite(Ds3231::REG_SECONDS, regs, sizeof(regs))) {
        log_warn("time: DS3231 write failed (check wiring)");
        return;
    }
    uint8_t status;
    if (rtcRead(Ds3231::REG_STATUS, &status, 1) && Ds3231::oscillatorStopped(status)) {
        uint8_t cleared = status & static_cast<uint8_t>(~Ds3231::STATUS_OSF);
        rtcWrite(Ds3231::REG_STATUS, &cleared, 1);
    }
}

static void applyTz() {
    const char* tz;
    if (s_tz_pending) {
        tz = *s_pending_tz ? s_pending_tz : s_config_tz.c_str();
    } else if (s_tz_setting && *s_tz_setting->get()) {
        tz = s_tz_setting->get();
    } else {
        tz = s_config_tz.c_str();
    }
    setenv("TZ", tz, 1);
    tzset();
}

class TimeKeeper : public ConfigurableModule {
public:
    TimeKeeper(const char* name) : ConfigurableModule(name) {}

    TimeKeeper(const TimeKeeper&)            = delete;
    TimeKeeper(TimeKeeper&&)                 = delete;
    TimeKeeper& operator=(const TimeKeeper&) = delete;
    TimeKeeper& operator=(TimeKeeper&&)      = delete;

    virtual ~TimeKeeper() = default;

    static bool valid() { return Clock::isSet(); }

    void init() override {
        if (!s_tz_setting) {
            s_tz_setting = new StringSetting(
                "POSIX TZ override (empty = config time:tz)", EXTENDED, WG, NULL, "Time/Zone", "", 0, 64);
        }
        s_config_tz = _tz;
        applyTz();  // effective TZ = $Time/Zone if set, else config tz
        if (_ntp) {
            sntp_setoperatingmode(SNTP_OPMODE_POLL);
            sntp_setservername(0, _server.c_str());
            sntp_set_time_sync_notification_cb(synced);
            sntp_init();
        }
        rtcInit();
        log_info("time: tz " << getenv("TZ") << (_ntp ? " ntp " : " no ntp") << (_ntp ? _server : ""));

        if (!_commands_made) {
            _commands_made = true;
            new UserCommand(NULL, "Time/Show", showTime, nullptr, WG, false);
            new UserCommand(NULL, "Time/Set", setTime, nullptr, WG, false);
            new UserCommand(NULL, "Time/Zone", setZone, nullptr, WG, false);
            new UserCommand(NULL, "Time/RTC", showRtc, nullptr, WG, false);
        }
    }

    void deinit() override {
        if (_ntp) {
            sntp_stop();
        }
    }

    void validate() override {}
    void afterParse() override {}
    void group(Configuration::HandlerBase& handler) override {
        handler.item("ntp", _ntp);
        handler.item("server", _server);
        handler.item("tz", _tz);
        handler.item("rtc_i2c", _rtc_i2c, -1, MAX_N_I2C - 1);
    }

private:
    static void synced(struct timeval* tv) {
        log_info("time: synced via NTP");
        rtcStore(tv ? tv->tv_sec : time(nullptr));
    }

    // Restore the system clock from the DS3231 at boot (only if nothing has set it
    // yet) and report what was found.  Runs from init(); Main initializes the i2c
    // buses before the modules.
    void rtcInit() {
        s_rtc = nullptr;
        if (_rtc_i2c < 0) {
            return;
        }
        if (!config->_i2c[_rtc_i2c]) {
            log_error("time: rtc_i2c " << _rtc_i2c << " but no i2c" << _rtc_i2c << ": section is configured");
            return;
        }
        s_rtc = config->_i2c[_rtc_i2c];

        uint8_t status;
        if (!rtcRead(Ds3231::REG_STATUS, &status, 1)) {
            log_error("time: DS3231 not answering at 0x68 on i2c" << _rtc_i2c << " (check wiring, power and pull-ups)");
            return;
        }
        if (Ds3231::oscillatorStopped(status)) {
            log_warn("time: DS3231 oscillator-stopped flag set (new or dead battery); its time is ignored until the clock is set");
            return;
        }
        uint8_t regs[Ds3231::TIME_REGS];
        time_t  t = 0;
        if (!rtcRead(Ds3231::REG_SECONDS, regs, sizeof(regs)) || !Ds3231::decode(regs, t) || t < Ds3231::MIN_EPOCH) {
            log_warn("time: DS3231 holds no valid time; set the clock ($Time/Set or the app) to initialize it");
            return;
        }
        if (Clock::isSet()) {
            log_info("time: DS3231 present, system clock already set");
            return;
        }
        struct timeval tv = { t, 0 };
        settimeofday(&tv, NULL);
        log_info("time: clock restored from DS3231 (UTC epoch " << static_cast<long long>(t) << ")");
    }

    static Error showRtc(const char* value, AuthenticationLevel auth_level, Channel& out) {
        if (!s_rtc) {
            log_error_to(out, "No DS3231 configured (set time: rtc_i2c: 0 and an i2c0: section)");
            return Error::InvalidStatement;
        }
        uint8_t status;
        if (!rtcRead(Ds3231::REG_STATUS, &status, 1)) {
            log_error_to(out, "DS3231 not answering at 0x68 (check wiring, power and pull-ups)");
            return Error::FsFailedOpenFile;
        }
        uint8_t regs[Ds3231::TIME_REGS];
        time_t  t = 0;
        if (!rtcRead(Ds3231::REG_SECONDS, regs, sizeof(regs)) || !Ds3231::decode(regs, t)) {
            log_error_to(out, "DS3231 time registers are invalid; set the clock to initialize it");
            return Error::InvalidValue;
        }
        struct tm ut;
        gmtime_r(&t, &ut);
        char buf[32];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &ut);
        log_info_to(out, "DS3231 UTC: " << buf << (Ds3231::oscillatorStopped(status) ? " (oscillator stopped - NOT trustworthy)" : " (ok)"));
        return Error::Ok;
    }

    static Error showTime(const char* value, AuthenticationLevel auth_level, Channel& out) {
        time_t    t = time(nullptr);
        struct tm lt;
        localtime_r(&t, &lt);
        char buf[40];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %a", &lt);
        log_info_to(out, "Local time: " << buf << (valid() ? "" : " (NOT SET - no NTP sync or $Time/Set yet)"));
        return Error::Ok;
    }

    static Error setTime(const char* value, AuthenticationLevel auth_level, Channel& out) {
        if (!value || !*value) {
            log_error_to(out, "Usage: $Time/Set=<unix epoch seconds>");
            return Error::InvalidValue;
        }
        time_t t = static_cast<time_t>(strtoll(value, NULL, 10));
        if (t < EPOCH_2023) {
            log_error_to(out, "Epoch must be after 2023-01-01");
            return Error::InvalidValue;
        }
        struct timeval tv = { t, 0 };
        settimeofday(&tv, NULL);
        rtcStore(t);
        return showTime(NULL, auth_level, out);
    }

    static Error setZone(const char* value, AuthenticationLevel auth_level, Channel& out) {
        // "" clears the override -> config tz.  Clock::setTz applies the zone
        // immediately and, mid-run, defers the NVS write to the return to idle.
        Clock::setTz(value ? value : "");
        log_info_to(out, "TZ now " << getenv("TZ"));
        return Error::Ok;
    }

    bool        _ntp    = true;
    std::string _server = "pool.ntp.org";
    std::string _tz     = "UTC0";
    int32_t     _rtc_i2c = -1;  // i2c bus number carrying a DS3231, -1 = none

    bool _commands_made = false;
};

// ---- Clock:: wall-clock API (TimeKeeper.h) ----
namespace Clock {
    bool   isSet() { return time(nullptr) > EPOCH_2023; }
    time_t now() { return time(nullptr); }

    void localString(char* buf, size_t n) {
        time_t    t = time(nullptr);
        struct tm lt;
        localtime_r(&t, &lt);
        strftime(buf, n, "%Y-%m-%d %H:%M:%S", &lt);
    }

    const char* tz() {
        const char* z = getenv("TZ");
        return z ? z : "";
    }

    bool setEpoch(time_t t) {
        if (t < EPOCH_2023) {
            return false;
        }
        struct timeval tv = { t, 0 };
        settimeofday(&tv, NULL);
        rtcStore(t);
        return true;
    }

    bool setTz(const char* z) {
        if (!s_tz_setting) {
            // No time: config section -> apply for this session only (the app
            // re-syncs tz/epoch on connect anyway).
            setenv("TZ", (z && *z) ? z : "UTC0", 1);
            tzset();
            return true;
        }
        if (s_tz_setting->setStringValue(z ? z : "") == Error::Ok) {
            s_tz_pending = false;  // persisted; any parked mid-run value is stale
        } else {
            // Mid-run (Setting writes are idle-gated): apply now, persist on
            // the return to idle (TimePersist::poll).
            strlcpy(s_pending_tz, z ? z : "", sizeof(s_pending_tz));
            s_tz_pending = true;
        }
        applyTz();  // effective = pending else setting else config tz
        return true;
    }
}

// Persists a mid-run tz push once the machine is idle again.  A plain Module
// (not ConfigurableModule, which has no poll hook) so its poll() runs in the
// main polling loop, where a flash write is safe to attempt.
class TimePersist : public Module {
public:
    TimePersist(const char* name) : Module(name) {}
    void poll() override {
        if (!s_tz_pending || !(state_is(State::Idle) || state_is(State::Alarm))) {
            return;
        }
        char val[sizeof(s_pending_tz)];
        strlcpy(val, s_pending_tz, sizeof(val));
        if (s_tz_setting && s_tz_setting->setStringValue(val) == Error::Ok) {
            if (!strcmp(val, s_pending_tz)) {  // unless a newer push raced in
                s_tz_pending = false;
            }
            applyTz();
        }
    }
};

namespace {
    ConfigurableModuleFactory::InstanceBuilder<TimeKeeper> registration("time");
    ModuleFactory::InstanceBuilder<TimePersist>            persist_registration("time_persist", true);
}
