// Copyright (c) 2026 - FluidNC
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "gtest/gtest.h"
#include "src/Ds3231.h"

using namespace Ds3231;

TEST(Ds3231, EncodeKnownEpoch) {
    // 2026-11-28 02:03:04 UTC, a Saturday
    uint8_t regs[TIME_REGS];
    ASSERT_TRUE(encode(1795831384, regs));
    EXPECT_EQ(0x04, regs[0]);
    EXPECT_EQ(0x03, regs[1]);
    EXPECT_EQ(0x02, regs[2]);
    EXPECT_EQ(7, regs[3]);  // Sunday=1 .. Saturday=7
    EXPECT_EQ(0x28, regs[4]);
    EXPECT_EQ(0x11, regs[5]);
    EXPECT_EQ(0x26, regs[6]);
}

TEST(Ds3231, DecodeKnownRegisters) {
    const uint8_t regs[TIME_REGS] = { 0x04, 0x03, 0x02, 0x07, 0x28, 0x11, 0x26 };
    time_t        t               = 0;
    ASSERT_TRUE(decode(regs, t));
    EXPECT_EQ(1795831384, t);
}

TEST(Ds3231, RoundTripAcrossYearsAndLeapDays) {
    const time_t samples[] = {
        1672531200,  // 2023-01-01 00:00:00
        1709164799,  // 2024-02-28 23:59:59
        1709164800,  // 2024-02-29 00:00:00 (leap day)
        1709251199,  // 2024-02-29 23:59:59
        1709251200,  // 2024-03-01 00:00:00
        1767225599,  // 2025-12-31 23:59:59
        1767225600,  // 2026-01-01 00:00:00
        4070908799,  // 2098-12-31 23:59:59
    };
    for (time_t s : samples) {
        uint8_t regs[TIME_REGS];
        ASSERT_TRUE(encode(s, regs)) << s;
        time_t back = 0;
        ASSERT_TRUE(decode(regs, back)) << s;
        EXPECT_EQ(s, back);
    }
}

TEST(Ds3231, RoundTripEveryHalfDayForSeveralYears) {
    for (time_t s = 1672531200; s < 1672531200 + 4 * 366 * 86400LL; s += 43200 + 7) {
        uint8_t regs[TIME_REGS];
        ASSERT_TRUE(encode(s, regs));
        time_t back = 0;
        ASSERT_TRUE(decode(regs, back));
        ASSERT_EQ(s, back);
    }
}

TEST(Ds3231, EncodeRejectsOutOfRange) {
    uint8_t regs[TIME_REGS];
    EXPECT_FALSE(encode(0, regs));
    EXPECT_FALSE(encode(946684799, regs));   // 1999-12-31
    EXPECT_FALSE(encode(4102444800, regs));  // 2100-01-01
}

TEST(Ds3231, DecodeTwelveHourMode) {
    // 12-hour mode, 11 PM on 2026-01-01 -> 23:00
    const uint8_t pm[TIME_REGS] = { 0x00, 0x00, 0x40 | 0x20 | 0x11, 0x01, 0x01, 0x01, 0x26 };
    time_t        t             = 0;
    ASSERT_TRUE(decode(pm, t));
    EXPECT_EQ(1767308400, t);  // 2026-01-01 23:00:00 UTC

    // 12 AM -> 00:00 and 12 PM -> 12:00
    const uint8_t am12[TIME_REGS] = { 0x00, 0x00, 0x40 | 0x12, 0x01, 0x01, 0x01, 0x26 };
    const uint8_t pm12[TIME_REGS] = { 0x00, 0x00, 0x40 | 0x20 | 0x12, 0x01, 0x01, 0x01, 0x26 };
    time_t        a = 0, p = 0;
    ASSERT_TRUE(decode(am12, a));
    ASSERT_TRUE(decode(pm12, p));
    EXPECT_EQ(12 * 3600, p - a);
}

TEST(Ds3231, DecodeRejectsGarbage) {
    time_t t = 0;
    {
        const uint8_t bad[TIME_REGS] = { 0x5A, 0x00, 0x00, 1, 0x01, 0x01, 0x26 };  // sec digit 0xA
        EXPECT_FALSE(decode(bad, t));
    }
    {
        const uint8_t bad[TIME_REGS] = { 0x60, 0x00, 0x00, 1, 0x01, 0x01, 0x26 };  // sec 60
        EXPECT_FALSE(decode(bad, t));
    }
    {
        const uint8_t bad[TIME_REGS] = { 0x00, 0x00, 0x24, 1, 0x01, 0x01, 0x26 };  // hour 24
        EXPECT_FALSE(decode(bad, t));
    }
    {
        const uint8_t bad[TIME_REGS] = { 0x00, 0x00, 0x00, 1, 0x00, 0x01, 0x26 };  // day 0
        EXPECT_FALSE(decode(bad, t));
    }
    {
        const uint8_t bad[TIME_REGS] = { 0x00, 0x00, 0x00, 1, 0x01, 0x13, 0x26 };  // month 13
        EXPECT_FALSE(decode(bad, t));
    }
    {
        const uint8_t bad[TIME_REGS] = { 0x00, 0x00, 0x00, 1, 0x31, 0x02, 0x26 };  // Feb 31
        EXPECT_FALSE(decode(bad, t));
    }
    {
        const uint8_t bad[TIME_REGS] = { 0x00, 0x00, 0x00, 1, 0x29, 0x02, 0x25 };  // Feb 29 2025 (not leap)
        EXPECT_FALSE(decode(bad, t));
    }
    {
        const uint8_t all_ff[TIME_REGS] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
        EXPECT_FALSE(decode(all_ff, t));  // a floating bus reads 0xFF
    }
}

TEST(Ds3231, CenturyBitIgnored) {
    const uint8_t regs[TIME_REGS] = { 0x04, 0x03, 0x02, 0x07, 0x28, 0x11 | 0x80, 0x26 };
    time_t        t               = 0;
    ASSERT_TRUE(decode(regs, t));
    EXPECT_EQ(1795831384, t);
}

TEST(Ds3231, OscillatorStoppedFlag) {
    EXPECT_TRUE(oscillatorStopped(0x80));
    EXPECT_TRUE(oscillatorStopped(0x88));
    EXPECT_FALSE(oscillatorStopped(0x00));
    EXPECT_FALSE(oscillatorStopped(0x08));  // EN32kHz set, OSF clear
}
