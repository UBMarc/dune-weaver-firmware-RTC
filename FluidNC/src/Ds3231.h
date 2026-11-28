// Copyright (c) 2026 - FluidNC
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// DS3231 register <-> unix-epoch conversion.  Std-only (no I2C, no Arduino) so
// it is unit-tested natively; TimeKeeper owns the bus I/O.
//
// The chip is always kept in UTC.  The ESP32 system clock is UTC epoch and the
// timezone is applied separately (TZ), so storing UTC means a tz or DST change
// never needs an RTC rewrite.

#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>

namespace Ds3231 {
    constexpr uint8_t I2C_ADDRESS = 0x68;  // fixed, not changeable on the chip

    constexpr uint8_t REG_SECONDS = 0x00;  // 0x00..0x06: sec min hour wday date month year (BCD)
    constexpr uint8_t REG_STATUS  = 0x0F;
    constexpr uint8_t STATUS_OSF  = 0x80;  // oscillator stopped: time is not trustworthy

    constexpr size_t TIME_REGS = 7;

    // Plausible range for a stored time.  Matches TimeKeeper's EPOCH_2023 floor.
    constexpr time_t MIN_EPOCH = 1672531200;  // 2023-01-01 00:00:00 UTC

    // Encode a UTC epoch into the 7 time registers (24-hour mode).  Returns
    // false if the epoch is outside 2000..2099 (the chip's 2-digit year range).
    bool encode(time_t epoch, uint8_t regs[TIME_REGS]);

    // Decode the 7 time registers to a UTC epoch.  Accepts the 12-hour format
    // bit (a chip set by other software).  Returns false for malformed BCD or
    // out-of-range fields.
    bool decode(const uint8_t regs[TIME_REGS], time_t& epoch);

    // True if the status register says the oscillator stopped (battery dead or
    // never set), i.e. the stored time must not be used.
    inline bool oscillatorStopped(uint8_t status) {
        return (status & STATUS_OSF) != 0;
    }
}
