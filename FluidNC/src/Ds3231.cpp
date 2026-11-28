// Copyright (c) 2026 - FluidNC
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Ds3231.h"

#include <cstddef>

namespace Ds3231 {
    namespace {
        // Days from 1970-01-01 to y-m-d (proleptic Gregorian), Howard Hinnant's
        // algorithm.  Avoids timegm(), which is not portable to the native tests.
        int64_t daysFromCivil(int y, unsigned m, unsigned d) {
            y -= m <= 2;
            const int      era = (y >= 0 ? y : y - 399) / 400;
            const unsigned yoe = static_cast<unsigned>(y - era * 400);
            const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
            const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
            return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
        }

        void civilFromDays(int64_t z, int& y, unsigned& m, unsigned& d) {
            z += 719468;
            const int64_t  era = (z >= 0 ? z : z - 146096) / 146097;
            const unsigned doe = static_cast<unsigned>(z - era * 146097);
            const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
            const int64_t  yy  = static_cast<int64_t>(yoe) + era * 400;
            const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
            const unsigned mp  = (5 * doy + 2) / 153;
            d                  = doy - (153 * mp + 2) / 5 + 1;
            m                  = mp < 10 ? mp + 3 : mp - 9;
            y                  = static_cast<int>(yy + (m <= 2));
        }

        uint8_t toBcd(unsigned v) {
            return static_cast<uint8_t>(((v / 10) << 4) | (v % 10));
        }

        // Returns -1 for an invalid BCD digit pair.
        int fromBcd(uint8_t b) {
            const unsigned hi = b >> 4, lo = b & 0x0F;
            if (hi > 9 || lo > 9) {
                return -1;
            }
            return static_cast<int>(hi * 10 + lo);
        }
    }

    bool encode(time_t epoch, uint8_t regs[TIME_REGS]) {
        if (epoch < 946684800 /* 2000-01-01 */ || epoch >= 4102444800 /* 2100-01-01 */) {
            return false;
        }
        const int64_t days = static_cast<int64_t>(epoch / 86400);
        const int64_t secs = static_cast<int64_t>(epoch % 86400);

        int      y;
        unsigned m, d;
        civilFromDays(days, y, m, d);

        // 1970-01-01 was a Thursday.  The chip's weekday is a free 1..7 counter;
        // use Sunday=1 so it agrees with tm_wday + 1.
        const unsigned wday = static_cast<unsigned>((days + 4) % 7) + 1;

        regs[0] = toBcd(static_cast<unsigned>(secs % 60));
        regs[1] = toBcd(static_cast<unsigned>((secs / 60) % 60));
        regs[2] = toBcd(static_cast<unsigned>(secs / 3600));  // bit6 = 0: 24-hour mode
        regs[3] = static_cast<uint8_t>(wday);
        regs[4] = toBcd(d);
        regs[5] = toBcd(m);  // bit7 (century) left 0
        regs[6] = toBcd(static_cast<unsigned>(y - 2000));
        return true;
    }

    bool decode(const uint8_t regs[TIME_REGS], time_t& epoch) {
        const int sec = fromBcd(regs[0] & 0x7F);
        const int min = fromBcd(regs[1] & 0x7F);

        int hour;
        if (regs[2] & 0x40) {  // 12-hour mode: bit5 = PM, bits4..0 = 1..12
            const int h12 = fromBcd(regs[2] & 0x1F);
            if (h12 < 1 || h12 > 12) {
                return false;
            }
            const bool pm = (regs[2] & 0x20) != 0;
            hour          = (h12 % 12) + (pm ? 12 : 0);
        } else {
            hour = fromBcd(regs[2] & 0x3F);
        }

        const int date  = fromBcd(regs[4] & 0x3F);
        const int month = fromBcd(regs[5] & 0x1F);  // bit7 = century, ignored
        const int year  = fromBcd(regs[6]);

        if (sec < 0 || sec > 59 || min < 0 || min > 59 || hour < 0 || hour > 23 || date < 1 || date > 31 || month < 1 || month > 12 || year < 0) {
            return false;
        }

        const int      fullYear = 2000 + year;
        const int64_t  days     = daysFromCivil(fullYear, static_cast<unsigned>(month), static_cast<unsigned>(date));
        // Reject dates like Feb 31 / Apr 31 that civil math would silently roll over.
        int            ry;
        unsigned       rm, rd;
        civilFromDays(days, ry, rm, rd);
        if (ry != fullYear || rm != static_cast<unsigned>(month) || rd != static_cast<unsigned>(date)) {
            return false;
        }

        epoch = static_cast<time_t>(days * 86400 + hour * 3600 + min * 60 + sec);
        return true;
    }
}
