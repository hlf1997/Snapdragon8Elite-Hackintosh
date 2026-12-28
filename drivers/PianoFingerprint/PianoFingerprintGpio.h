// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "../common/PianoIrq.h"
#include <string.h>

namespace pianofp {
namespace {

using namespace pianoirq::tlmm;
constexpr unsigned kResetGpio = 73, kIrqGpio = 85;
constexpr uint64_t kResetPa = kBase + kResetGpio * kStride;
constexpr uint64_t kIrqPa = kBase + kIrqGpio * kStride;
static_assert(kResetPa == 0x0f149000 && kIrqPa == 0x0f155000);
static_assert(!reserved(kResetGpio) && !reserved(kIrqGpio));

constexpr uint32_t kOutputEnable = 1u << 9, kOutputHigh = 1u << 1;
constexpr uint32_t kGpioConfigMask = 0x3ff, kPullDown = 1;
constexpr uint32_t kSupplyMillivolts = 3200, kSupplyMode = 3;

// SM8750 PDC v3.2 direct wake route for TLMM GPIO 85 (Linux pinctrl-sm8750.c {85, 124},
// sm8750.dtsi qcom,pdc-ranges <98 609 32> -> SPI 635 -> GIC INTID 667).
constexpr unsigned kIrqPdcPin = 124u;
constexpr int kIrqPdcSpi = pianoirq::pdcSpi(kIrqPdcPin);
constexpr uint32_t kIrqPdcIntid = pianoirq::intid(uint32_t(kIrqPdcSpi));
static_assert(kIrqPdcSpi == 635 && kIrqPdcIntid == 667u);
constexpr uint32_t kPdcSize = 0x10000u;
constexpr uint32_t kPdcVersionReg = 0x1000u;
constexpr uint32_t kPdcMinVersion = 0x00030200u;
constexpr uint32_t kPdcIrqCfgOff = pianoirq::pdcIrqCfg(kIrqPdcPin);
static_assert(kPdcIrqCfgOff == 0x300u);
constexpr uint32_t kPdcTypeMask = 0x7u;
constexpr uint32_t kPdcEdgeRising = 6u;
constexpr uint32_t kPdcIrqEnable = 1u << 3;
constexpr uint32_t kPdcGpioMask = 1u << 4;
constexpr uint32_t kPdcGpioSts = 1u << 5;
constexpr uint64_t kPdcSpiCfgPagePa = 0x16440000ULL;
constexpr uint32_t kPdcSpiCfgPageOff = 0xF0u;
constexpr uint32_t kPdcSpiCfgWordOff = kPdcSpiCfgPageOff + (uint32_t(kIrqPdcSpi) / 32u) * 4u;
constexpr uint32_t kPdcSpiCfgBit = 1u << (uint32_t(kIrqPdcSpi) % 32u);
static_assert(kPdcSpiCfgWordOff == 0x13cu && kPdcSpiCfgBit == (1u << 27));

inline uint32_t pdcIrqCfgArm(uint32_t cur) {
    uint32_t v = (cur & ~kPdcTypeMask) | kPdcEdgeRising | kPdcIrqEnable;
    return v & ~(kPdcGpioMask | kPdcGpioSts);
}

inline uint32_t pdcIrqCfgDisarm(uint32_t cur) {
    return (cur & ~kPdcIrqEnable) | kPdcGpioMask;
}

inline uint32_t tlmmWakeArm(uint32_t cur) {
    // Keep TLMM summary IRQ disabled (bit 0 = 0); route GPIO 85 directly to PDC
    // via WAKEUP_ENABLE (bit 7) when WAKEUP_PRESENT (bit 6) is supported.
    uint32_t v = intrCfg(cur, Trigger::rising, false);
    if (v & kCfgWakeupPresent) v |= kCfgWakeupEnable;
    return v;
}

inline uint32_t tlmmWakeDisarm(uint32_t cur) {
    return cur & ~(kCfgWakeupEnable | kCfgEnable);
}

inline bool bootSeparator(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

inline unsigned fingerprintBootMode(const char *args) {
    constexpr char key[] = "piano-fingerprint=";
    while (args && *args) {
        while (bootSeparator(*args)) ++args;
        const char *end = args;
        while (*end && !bootSeparator(*end)) ++end;
        if (size_t(end - args) >= sizeof(key) && !memcmp(args, key, sizeof(key) - 1)) {
            unsigned mode = 0;
            for (const char *p = args + sizeof(key) - 1; p != end; ++p) {
                if (*p < '0' || *p > '9') return 0;
                const unsigned digit = unsigned(*p - '0');
                if (mode > (UINT32_MAX - digit) / 10) return 0;
                mode = mode * 10 + digit;
            }
            return mode;
        }
        args = end;
    }
    return 0;
}

// The backend supplies ordered MMIO reads/writes and a thread-context delay.
struct GoodixPins {
    uint32_t count = 0, level = 0;
    bool armed = false;

    template<class Io> void reset(Io &io, bool release) {
        const uint32_t old = io.readReset(kIo);
        io.writeReset(kIo, (old & ~kOutputHigh) | (release ? kOutputHigh : 0));
    }

    template<class Io> void disarm(Io &io) {
        io.writeIrq(kIntrCfg, io.readIrq(kIntrCfg) & ~kCfgEnable);
        io.writeIrq(kIntrStatus, 0);
        armed = false;
    }

    template<class Io> void configure(Io &io) {
        // Set the output latch low before switching GPIO73 to output.
        reset(io, false);
        io.writeReset(kCtl, (io.readReset(kCtl) & ~kGpioConfigMask) | kOutputEnable);
        io.writeIrq(kCtl, (io.readIrq(kCtl) & ~kGpioConfigMask) | kPullDown);
        io.writeIrq(kIntrCfg, intrCfg(io.readIrq(kIntrCfg), Trigger::rising, false));
        disarm(io);
        level = io.readIrq(kIo) & 1u;
    }

    template<class Io> void pulse(Io &io) {
        disarm(io);
        io.sleepMs(1);
        reset(io, false);
        io.sleepMs(10);
        reset(io, true);
        io.sleepMs(10);
    }

    template<class Io> void rearm(Io &io) {
        io.writeIrq(kIntrStatus, 0);
        // Raw status latches while masked. Keep the shared TLMM SPI quiet.
        io.writeIrq(kIntrCfg, intrCfg(io.readIrq(kIntrCfg), Trigger::rising, false));
        level = io.readIrq(kIo) & 1u;
        armed = true;
    }

    template<class Io> bool sample(Io &io) {
        const uint32_t previous = level;
        level = io.readIrq(kIo) & 1u;
        if (!armed || (!(io.readIrq(kIntrStatus) & 1u) && (previous || !level))) return false;
        disarm(io);
        ++count;
        return true;
    }
};

} // namespace
} // namespace pianofp
