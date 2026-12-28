// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PianoFingerprint.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <PianoPowerContract.h>
#include "../PianoPower/QcomRpmh.h"

extern "C" {
extern volatile uint32_t sm8750_rpmh_drv2_owner;
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
}

OSDefineMetaClassAndStructors(PianoFingerprint, IOService)

namespace {

using namespace pianofp;
constexpr uint32_t kPollIdlePeriodMs = 20;
constexpr uint32_t kPollActivePeriodMs = 5;

class Lock {
public:
    explicit Lock(IOLock *lock) : lock_(lock) { IOLockLock(lock_); }
    ~Lock() { IOLockUnlock(lock_); }
private:
    IOLock *const lock_;
};

IOMemoryMap *mapDevice(uint64_t pa, uint32_t bytes) {
    auto *memory = IODeviceMemory::withRange(pa, bytes);
    if (!memory) return nullptr;
    auto *map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    if (map && !map->getVirtualAddress()) {
        map->release();
        return nullptr;
    }
    return map;
}

uint32_t findRail() {
    constexpr uint64_t kCmdDbPa = 0x81C60000ULL;
    constexpr uint32_t kCmdDbSize = 0x20000u;
    constexpr uint32_t kCmdDbSlvVrm = 4u;
    auto *map = mapDevice(kCmdDbPa, kCmdDbSize);
    if (!map) return 0;
    auto *db = static_cast<uint32_t *>(IOMallocData(kCmdDbSize));
    QcomRpmhResource resource = {};
    if (db) {
        const auto va = uintptr_t(map->getVirtualAddress());
        for (unsigned i = 0; i < kCmdDbSize / sizeof(*db); ++i)
            db[i] = pianoirq::rd32(va + i * sizeof(*db));
        if (qcom_cmd_db_find(reinterpret_cast<uint8_t *>(db), kCmdDbSize, "ldob9", &resource) != QcomRpmhOk)
            resource.address = 0;
        IOFreeData(db, kCmdDbSize);
    }
    map->release();
    // VRM base address must leave room for the enable and mode registers.
    return ((resource.address >> 16) & 7) == kCmdDbSlvVrm && !(resource.address & 0xf) ? resource.address : 0;
}

IOReturn rpmhWriteActive(const uint32_t *addrs, const uint32_t *vals, unsigned count) {
    constexpr uint64_t kRscDrv2Pa = 0x16520000ULL;
    constexpr uint32_t kRscSize = 0x00010000u;
    constexpr uint32_t kRscTcsOff = 0x00000D00u;
    constexpr uint32_t kDrv2TagFp = 0x46504944u; // 'FPID'
    if (!addrs || !vals || count == 0u || count > 4u) return kIOReturnBadArgument;
    auto *map = mapDevice(kRscDrv2Pa, kRscSize);
    if (!map) return kIOReturnNoMemory;
    const auto va = uintptr_t(map->getVirtualAddress());
    bool locked = false;
    for (unsigned step = 0; step < 200000u; ++step) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, kDrv2TagFp,
                                        false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            locked = true;
            break;
        }
        IODelay(10);
    }
    if (!locked) {
        map->release();
        return kIOReturnBusy;
    }
    const QcomRscLayout layout = qcom_rsc_layout(pianoirq::rd32(va));
    constexpr unsigned kTcs = 1u;
    const uint32_t irqBit = 1u << kTcs;
    QcomRpmhWrite writes[20]{};
    const unsigned n = qcom_rpmh_active_request(&layout, kTcs, addrs, vals, count, writes, 20u);
    IOReturn ret = kIOReturnSuccess;
    if (!n) {
        ret = kIOReturnBadArgument;
    } else {
        const uint32_t irqEn = pianoirq::rd32(va + kRscTcsOff);
        if ((irqEn & irqBit) == 0u) {
            pianoirq::wr32(va + kRscTcsOff, irqEn | irqBit);
            pianoirq::dsb();
        }
        pianoirq::wr32(va + kRscTcsOff + layout.irq_clear, irqBit);
        pianoirq::dsb();
        for (unsigned i = 0; i < n; ++i) {
            pianoirq::wr32(va + kRscTcsOff + writes[i].offset, writes[i].value);
            pianoirq::dsb();
        }
        bool done = false;
        for (unsigned t = 0; t < 200u; ++t) {
            if (pianoirq::rd32(va + kRscTcsOff + layout.irq_status) & irqBit) {
                done = true;
                break;
            }
            IODelay(200);
        }
        const unsigned m = qcom_rpmh_finish(&layout, kTcs, writes, 20u);
        for (unsigned i = 0; i < m; ++i) {
            pianoirq::wr32(va + kRscTcsOff + writes[i].offset, writes[i].value);
            pianoirq::dsb();
        }
        if (!done) ret = kIOReturnTimeout;
    }
    uint32_t expected = kDrv2TagFp;
    (void)__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, 0u,
                                      false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    map->release();
    return ret;
}

} // namespace

uint32_t PianoFingerprint::PinIo::readReset(uint32_t offset) const {
    const uint32_t v = pianoirq::rd32(reset + offset);
    pianoirq::dsb();
    return v;
}
uint32_t PianoFingerprint::PinIo::readIrq(uint32_t offset) const {
    const uint32_t v = pianoirq::rd32(irq + offset);
    pianoirq::dsb();
    return v;
}
void PianoFingerprint::PinIo::writeReset(uint32_t offset, uint32_t value) const {
    pianoirq::wr32(reset + offset, value);
    pianoirq::dsb();
}
void PianoFingerprint::PinIo::writeIrq(uint32_t offset, uint32_t value) const {
    pianoirq::wr32(irq + offset, value);
    pianoirq::dsb();
}
void PianoFingerprint::PinIo::sleepMs(uint32_t ms) const { IOSleep(ms); }

bool PianoFingerprint::start(IOService *provider) {
    mode_ = fingerprintBootMode(PE_boot_args());
    if (!mode_ || !IOService::start(provider)) return false;
    sessionLock_ = IOLockAlloc();
    pinsLock_ = IOLockAlloc();
    powerCall_ = thread_call_allocate(powerWorker, this);
    resetMap_ = mapDevice(kResetPa, kStride);
    irqMap_ = mapDevice(kIrqPa, kStride);
    if (!sessionLock_ || !pinsLock_ || !powerCall_ || !resetMap_ || !irqMap_) return false;

    io_ = {uintptr_t(resetMap_->getVirtualAddress()), uintptr_t(irqMap_->getVirtualAddress())};
    initPdcWake();
    qtee_.setVerbose(mode_ == 2);
    // Reserve the 12 MiB contiguous TA staging buffer early at boot while RAM is unfragmented,
    // preventing late-boot -ENOMEM (-12) failures when loading the 11.7 MiB gfpia.mdt image.
    qtee_.preallocateTaBuffer();
    if (pianopower::join(this) != kIOReturnSuccess) {
        PMstop();
        qtee_.shutdown();
        qtee_.releasePreallocatedTaBuffer();
        return false;
    }
    pmJoined_ = true;
    setProperty("PianoFingerprintABI", PIANO_FP_ABI_VERSION, 32);
    setProperty("PianoFingerprintBootMode", mode_, 32);
    setProperty("PianoFingerprintSensor", "Goodix gf3656zs1");
    setProperty("PianoFingerprintRail", "vreg_l9b_3p3");
    setProperty("PianoFingerprintIrqMode", "TLMM raw latch poll");
    setProperty("PianoFingerprintPdcWakeReady", pdcAttached_);
    if (pdcAttached_) {
        // Arm/disarm PDC pin 124 inside IOCPU Quiesce/Active (interrupts disabled, CPUs frozen)
        // so PDC-enable sync edges never fire prematurely before s2idle begins.
        setProperty("IOPlatformQuiesceAction", 95000u, 32);
        setProperty("IOPlatformActiveAction", 95000u, 32);
    }
    {
        Lock lock(sessionLock_);
        publishStatus();
    }
    registerService();
    return true;
}

void PianoFingerprint::stop(IOService *provider) {
    {
        Lock lock(sessionLock_);
        Lock pins(pinsLock_);
        stopping_ = true;
        sleepWakeEnabled_ = false;
        disarmPdcWakeLocked();
        parkSensor();
    }
    if (pmJoined_) {
        PMstop();
        pmJoined_ = false;
    }
    thread_call_cancel_wait(powerCall_);
    {
        Lock lock(sessionLock_);
        qtee_.shutdown();
        qtee_.releasePreallocatedTaBuffer();
    }
    IOService::stop(provider);
}

void PianoFingerprint::free() {
    qtee_.shutdown();
    qtee_.releasePreallocatedTaBuffer();
    if (powerCall_) thread_call_free(powerCall_);
    if (gicdMap_) gicdMap_->release();
    if (pdcSpiCfgMap_) pdcSpiCfgMap_->release();
    if (pdcMap_) pdcMap_->release();
    if (resetMap_) resetMap_->release();
    if (irqMap_) irqMap_->release();
    if (sessionLock_) IOLockFree(sessionLock_);
    if (pinsLock_) IOLockFree(pinsLock_);
    IOService::free();
}

// Lock order is session, then pins. IRQ polling only takes pins. PM takes the
// same locks so VFS/SMC work and new GPIO commands cannot cross the park.
bool PianoFingerprint::restoreSensor(bool pulse) {
    if (!powered_) {
        if (!rail_) rail_ = findRail();
        if (!rail_) {
            powerError_ = kIOReturnNotFound;
            return false;
        }
        const uint32_t addrs[3] = {rail_ + 8, rail_, rail_ + 4};
        const uint32_t vals[3] = {kSupplyMode, kSupplyMillivolts, 1};
        railVoted_ = true; // a failed batch may still have applied its enable
        powerError_ = rpmhWriteActive(addrs, vals, 3);
        if (powerError_) {
            const uint32_t disAddr = rail_ + 4, disVal = 0;
            if (!rpmhWriteActive(&disAddr, &disVal, 1)) railVoted_ = false;
            return false;
        }
        IOSleep(2); // let vreg_l9b_3p3 settle before releasing GPIO73 reset
        pins_.configure(io_);
        powered_ = true;
    }
    if (pulse) {
        pins_.pulse(io_);
        sensorReady_ = true;
        ++generation_;
    }
    powerError_ = 0;
    return true;
}

void PianoFingerprint::parkSensor() {
    if (powered_) {
        pins_.disarm(io_);
        pins_.reset(io_, false);
        powered_ = sensorReady_ = false;
        pins_.level = 0;
        ++generation_;
        qtee_.invalidateController();
    }
    if (railVoted_) {
        const uint32_t disAddr = rail_ + 4, disVal = 0;
        powerError_ = rpmhWriteActive(&disAddr, &disVal, 1);
        if (!powerError_) railVoted_ = false;
    }
    IOLockWakeup(pinsLock_, &pins_, false);
}

void PianoFingerprint::pdcWakeIsr(void *context) {
    auto *self = static_cast<PianoFingerprint *>(context);
    (void)armcpu_spi_mask(kIrqPdcIntid, true);
    if (self->pdcVa_) {
        const uint32_t cur = pianoirq::rd32(self->pdcVa_ + kPdcIrqCfgOff);
        pianoirq::wr32(self->pdcVa_ + kPdcIrqCfgOff, pdcIrqCfgDisarm(cur));
        pianoirq::dsb();
    }
    if (self->io_.irq) {
        const uint32_t cfg = pianoirq::rd32(self->io_.irq + kIntrCfg);
        pianoirq::wr32(self->io_.irq + kIntrCfg, tlmmWakeDisarm(cfg));
        pianoirq::wr32(self->io_.irq + kIntrStatus, 0u);
        pianoirq::dsb();
    }
    __atomic_store_n(&self->pdcWakeFired_, true, __ATOMIC_RELEASE);
    __atomic_add_fetch(&self->sleepWakeCount_, 1u, __ATOMIC_ACQ_REL);
}

void PianoFingerprint::initPdcWake() {
    pdcMap_ = mapDevice(pianoirq::kPdc, kPdcSize);
    pdcSpiCfgMap_ = mapDevice(kPdcSpiCfgPagePa, 0x1000u);
    gicdMap_ = mapDevice(pianoirq::kGicd, pianoirq::kGicdBytes);
    if (!pdcMap_ || !pdcSpiCfgMap_) return;
    pdcVa_ = uintptr_t(pdcMap_->getVirtualAddress());
    pdcSpiCfgVa_ = uintptr_t(pdcSpiCfgMap_->getVirtualAddress());
    if (gicdMap_) gicdVa_ = uintptr_t(gicdMap_->getVirtualAddress());
    const uint32_t ver = pianoirq::rd32(pdcVa_ + kPdcVersionReg);
    pdcDiag_.ver = ver;
    if (ver == 0xffffffffu || ver < kPdcMinVersion) return;
    // Ensure PDC pin 124 is disarmed before attaching its GIC SPI.
    const uint32_t cur = pianoirq::rd32(pdcVa_ + kPdcIrqCfgOff);
    pdcDiag_.pdcInit = cur;
    pdcDiag_.spiInit = pianoirq::rd32(pdcSpiCfgVa_ + kPdcSpiCfgWordOff);
    pdcDiag_.tlmmInit = io_.readIrq(kIntrCfg);
    pianoirq::wr32(pdcVa_ + kPdcIrqCfgOff, pdcIrqCfgDisarm(cur));
    pianoirq::dsb();
    if (armcpu_spi_attach(kIrqPdcIntid, true, pdcWakeIsr, this, nullptr, nullptr) == kIOReturnSuccess) {
        (void)armcpu_spi_mask(kIrqPdcIntid, true);
        pdcAttached_ = true;
    }
}

void PianoFingerprint::armPdcWakeLocked() {
    if (!pdcAttached_ || !pdcVa_ || !pdcSpiCfgVa_) return;
    __atomic_store_n(&pdcWakeFired_, false, __ATOMIC_RELEASE);
    const uint32_t io0 = io_.readIrq(kIo) & 1u;
    const uint32_t sts0 = io_.readIrq(kIntrStatus) & 1u;
    pdcDiag_.armIo = io0;
    pdcDiag_.armSts = sts0;
    const uint32_t cfg = io_.readIrq(kIntrCfg);
    io_.writeIrq(kIntrCfg, tlmmWakeArm(cfg));
    io_.writeIrq(kIntrStatus, 0u);
    const uint32_t pcfg = pianoirq::rd32(pdcVa_ + kPdcIrqCfgOff);
    pianoirq::wr32(pdcVa_ + kPdcIrqCfgOff, pdcIrqCfgArm(pcfg));
    const uint32_t spiCfg = pianoirq::rd32(pdcSpiCfgVa_ + kPdcSpiCfgWordOff);
    pianoirq::wr32(pdcSpiCfgVa_ + kPdcSpiCfgWordOff, spiCfg & ~kPdcSpiCfgBit);
    pianoirq::dsb();
    // Wait for PDC-to-GIC clock-domain synchronizer (19.2 MHz AOSS -> GICD) so any
    // enable-transition glitch finishes propagating, then flush TLMM/GICD latches.
    IODelay(150);
    io_.writeIrq(kIntrStatus, 0u);
    pdcDiag_.armTlmm = io_.readIrq(kIntrCfg);
    pdcDiag_.armPdc = pianoirq::rd32(pdcVa_ + kPdcIrqCfgOff);
    pdcDiag_.armSpi = pianoirq::rd32(pdcSpiCfgVa_ + kPdcSpiCfgWordOff);
    constexpr uint32_t kGicdIspendr = 0x200u + 4u * (kIrqPdcIntid / 32u);
    constexpr uint32_t kGicdIcpendr = 0x280u + 4u * (kIrqPdcIntid / 32u);
    const uint32_t gbit = pianoirq::gicdBit(kIrqPdcIntid);
    if (gicdVa_) {
        pdcDiag_.armGicdPre = (pianoirq::rd32(gicdVa_ + kGicdIspendr) & gbit) ? 1u : 0u;
        if (io0 == 0u) {
            pianoirq::wr32(gicdVa_ + kGicdIcpendr, gbit);
            pianoirq::dsb();
            IODelay(20);
            pianoirq::wr32(gicdVa_ + kGicdIcpendr, gbit);
            pianoirq::dsb();
        } else {
            // Finger is already touching sensor right as Quiesce runs: assert pending so s2idle exits immediately.
            pianoirq::wr32(gicdVa_ + kGicdIspendr, gbit);
            pianoirq::dsb();
        }
        pdcDiag_.armGicdPost = (pianoirq::rd32(gicdVa_ + kGicdIspendr) & gbit) ? 1u : 0u;
    }
    if (armcpu_spi_mask(kIrqPdcIntid, false) == kIOReturnSuccess) {
        pdcWakeArmed_ = true;
    } else {
        pianoirq::wr32(pdcVa_ + kPdcIrqCfgOff, pdcIrqCfgDisarm(pcfg));
        io_.writeIrq(kIntrCfg, tlmmWakeDisarm(cfg));
        io_.writeIrq(kIntrStatus, 0u);
        pianoirq::dsb();
        pdcWakeArmed_ = false;
    }
}

void PianoFingerprint::disarmPdcWakeLocked() {
    if (pdcAttached_) {
        (void)armcpu_spi_mask(kIrqPdcIntid, true);
        if (pdcVa_) {
            const uint32_t pcfg = pianoirq::rd32(pdcVa_ + kPdcIrqCfgOff);
            pianoirq::wr32(pdcVa_ + kPdcIrqCfgOff, pdcIrqCfgDisarm(pcfg));
            pianoirq::dsb();
        }
        if (gicdVa_) {
            constexpr uint32_t kGicdIcpendr = 0x280u + 4u * (kIrqPdcIntid / 32u);
            pianoirq::wr32(gicdVa_ + kGicdIcpendr, pianoirq::gicdBit(kIrqPdcIntid));
            pianoirq::dsb();
        }
    }
    if (pdcWakeArmed_ && io_.irq) {
        io_.writeIrq(kIntrCfg, tlmmWakeDisarm(io_.readIrq(kIntrCfg)));
        io_.writeIrq(kIntrStatus, 0u);
    }
    pdcWakeArmed_ = false;
}

IOReturn PianoFingerprint::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                                void *param1, void *param2, void *param3, void *param4) {
    if (functionName && functionName->isEqualTo("IOPlatformQuiesceAction")) {
        // Runs inside piano_s2idle_enter with interrupts disabled and secondary CPUs frozen: no locks.
        if (__atomic_load_n(&keptAcrossSleep_, __ATOMIC_ACQUIRE) && !stopping_ && powered_ && sensorReady_ && pdcAttached_) {
            armPdcWakeLocked();
        }
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo("IOPlatformActiveAction")) {
        // Runs immediately after piano_s2idle_loop exits, before interrupts re-enable: capture
        // the wake latch and disarm PDC cleanly so no stale ISR races with resume.
        if (pdcWakeArmed_) {
            uint32_t gicdPend = 0u, tlmmSts = 0u, tlmmIo = 0u;
            if (gicdVa_) {
                constexpr uint32_t kGicdIspendr = 0x200u + 4u * (kIrqPdcIntid / 32u);
                if (pianoirq::rd32(gicdVa_ + kGicdIspendr) & pianoirq::gicdBit(kIrqPdcIntid)) gicdPend = 1u;
            }
            if (io_.irq) {
                tlmmSts = io_.readIrq(kIntrStatus) & 1u;
                tlmmIo = io_.readIrq(kIo) & 1u;
            }
            pdcDiag_.actGicd = gicdPend;
            pdcDiag_.actSts = tlmmSts;
            pdcDiag_.actIo = tlmmIo;
            pdcDiag_.actPdc = pdcVa_ ? pianoirq::rd32(pdcVa_ + kPdcIrqCfgOff) : 0u;
            if (gicdPend || tlmmSts || tlmmIo) {
                __atomic_store_n(&pdcWakeFired_, true, __ATOMIC_RELEASE);
                __atomic_add_fetch(&sleepWakeCount_, 1u, __ATOMIC_ACQ_REL);
            }
            disarmPdcWakeLocked();
        }
        return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

void PianoFingerprint::applyPower(bool on) {
    bool wokeByFingerprint = false;
    bool touchedDuringSleepEntry = false;
    {
        Lock lock(pinsLock_);
        systemOn_ = on;
        if (!on || stopping_) {
            disarmPdcWakeLocked();
            if (!stopping_ && owner_ && sleepWakeEnabled_ && powered_ && sensorReady_ && pdcAttached_) {
                keptAcrossSleep_ = true;
                __atomic_store_n(&pdcWakeFired_, false, __ATOMIC_RELEASE);
                if (io_.irq && (io_.readIrq(kIo) & 1u)) touchedDuringSleepEntry = true;
            } else {
                keptAcrossSleep_ = false;
                parkSensor();
            }
        } else {
            disarmPdcWakeLocked();
            wokeByFingerprint = __atomic_exchange_n(&pdcWakeFired_, false, __ATOMIC_ACQ_REL);
            if (keptAcrossSleep_) {
                keptAcrossSleep_ = false;
                if (powered_ && sensorReady_) {
                    pins_.rearm(io_);
                    if (wokeByFingerprint) ++pins_.count;
                }
            } else if (owner_ && !sensorReady_) {
                restoreSensor(true);
            }
        }
        powerTransition_ = false;
        IOLockWakeup(pinsLock_, &pins_, false);
    }
    publishStatus();
    if (!on && touchedDuringSleepEntry) {
        (void)pianopower::cancelSystemSleep("PianoFingerprint", "fingerprint touch during sleep entry");
    }
    if (on && wokeByFingerprint) {
        if (IOPMrootDomain *root = getPMRootDomain()) {
            root->requestUserActive(this, "PianoFingerprint sleep wake");
        }
    }
}

void PianoFingerprint::powerWorker(thread_call_param_t context, thread_call_param_t param) {
    auto *self = static_cast<PianoFingerprint *>(context);
    {
        Lock lock(self->sessionLock_);
        self->applyPower(reinterpret_cast<uintptr_t>(param) == pianopower::kOn);
    }
    self->acknowledgeSetPowerState();
}

IOReturn PianoFingerprint::setPowerState(unsigned long state, IOService *) {
    {
        Lock lock(pinsLock_);
        if (stopping_) return pianopower::kAckNow;
        powerTransition_ = true;
        IOLockWakeup(pinsLock_, &pins_, false);
    }
    if (!IOLockTryLock(sessionLock_)) {
        thread_call_enter1(powerCall_, reinterpret_cast<void *>(uintptr_t(state)));
        return 30000000; // microseconds, with explicit acknowledgment by powerWorker
    }
    applyPower(state == pianopower::kOn);
    IOLockUnlock(sessionLock_);
    return pianopower::kAckNow;
}

IOReturn PianoFingerprint::newUserClient(task_t task, void *security, UInt32 type,
                                         OSDictionary *properties, IOUserClient **out) {
    if (!out) return kIOReturnBadArgument;
    *out = nullptr;
    if (!mode_ || !sessionLock_ || type != PIANO_FP_OPEN_TYPE) return kIOReturnUnsupported;
    if (!task || task != current_task() ||
        IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;

    Lock lock(sessionLock_);
    if (stopping_) return kIOReturnOffline;
    if (owner_) return kIOReturnExclusiveAccess;
    auto *client = new PianoFingerprintUserClient;
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    {
        Lock pins(pinsLock_);
        owner_ = client;
        if (systemOn_ && !powerTransition_ && !sensorReady_) restoreSensor(true);
    }
    publishStatus();
    *out = client;
    return kIOReturnSuccess;
}

IOReturn PianoFingerprint::newUserClient(task_t task, void *security, UInt32 type, IOUserClient **out) {
    return newUserClient(task, security, type, nullptr, out);
}

void PianoFingerprint::releaseClient(PianoFingerprintUserClient *client) {
    Lock lock(sessionLock_);
    Lock pins(pinsLock_);
    if (owner_ == client) {
        owner_ = nullptr;
        sleepWakeEnabled_ = false;
        disarmPdcWakeLocked();
        if (powered_) pins_.disarm(io_);
        IOLockWakeup(pinsLock_, &pins_, false);
    }
}

void PianoFingerprint::fillIrq(PianoFpIrqStatus &out, uint32_t flags) {
    out = {pins_.count, pins_.level, flags | (pins_.armed ? uint32_t(PianoFpIrqArmed) : 0u), generation_};
}

IOReturn PianoFingerprint::irqMethod(PianoFingerprintUserClient *client, uint32_t selector,
                                     const PianoFpIrqWaitRequest *wait, PianoFpIrqStatus &out) {
    Lock lock(pinsLock_);
    if (owner_ != client || stopping_) return kIOReturnOffline;
    if (!systemOn_ || powerTransition_ || !sensorReady_) return kIOReturnNotReady;
    if (selector == PianoFpIrqRearm) {
        pins_.sample(io_);
        pins_.rearm(io_);
        fillIrq(out);
        IOLockWakeup(pinsLock_, &pins_, false);
        return kIOReturnSuccess;
    }
    if (wait->timeoutMs > PIANO_FP_IRQ_WAIT_MAX_MS) return kIOReturnBadArgument;
    const uint32_t generation = generation_;
    const uint64_t expires = pianoirq::nowMs() + wait->timeoutMs;
    for (;;) {
        if (owner_ != client || stopping_) return kIOReturnOffline;
        if (!systemOn_ || powerTransition_ || !sensorReady_) return kIOReturnNotReady;
        if (pins_.sample(io_)) IOLockWakeup(pinsLock_, &pins_, false);
        if (pins_.count != wait->lastCount || generation_ != generation) break;
        const uint64_t now = pianoirq::nowMs();
        if (now >= expires) {
            fillIrq(out, PianoFpIrqTimedOut);
            return kIOReturnSuccess;
        }
        const uint64_t remain = expires - now;
        const uint32_t pollPeriod = pins_.level ? kPollActivePeriodMs : kPollIdlePeriodMs;
        const uint32_t interval = pins_.armed && remain > pollPeriod ? pollPeriod : uint32_t(remain);
        uint64_t deadline;
        clock_interval_to_deadline(interval, NSEC_PER_MSEC, &deadline);
        if (IOLockSleepDeadline(pinsLock_, &pins_, deadline, THREAD_INTERRUPTIBLE) == THREAD_INTERRUPTED)
            return kIOReturnAborted;
    }
    fillIrq(out, pins_.count != wait->lastCount ? PianoFpIrqChanged : 0u);
    return kIOReturnSuccess;
}

IOReturn PianoFingerprint::reset(const PianoFpResetRequest &req, PianoFpIrqStatus &out) {
    if (req.reserved || req.action > PianoFpResetRelease) return kIOReturnBadArgument;
    Lock lock(pinsLock_);
    if (!restoreSensor(false)) return kIOReturnNotReady;
    if (req.action == PianoFpResetPulse) {
        pins_.pulse(io_);
    } else {
        pins_.disarm(io_);
        pins_.reset(io_, req.action == PianoFpResetRelease);
        if (req.action == PianoFpResetRelease) io_.sleepMs(10);
    }
    sensorReady_ = req.action != PianoFpResetAssert;
    pins_.sample(io_);
    qtee_.invalidateController();
    ++generation_;
    fillIrq(out);
    IOLockWakeup(pinsLock_, &pins_, false);
    return kIOReturnSuccess;
}

IOReturn PianoFingerprint::setSleepWake(const PianoFpSleepWakeRequest &req, PianoFpInfo &out) {
    if (req.reserved || req.enabled > PianoFpSleepWakeTrigger) return kIOReturnBadArgument;
    if (req.enabled == PianoFpSleepWakeTrigger) {
        (void)pianopower::cancelSystemSleep("PianoFingerprint", "fingerprint wake");
        if (IOPMrootDomain *root = getPMRootDomain()) {
            root->requestUserActive(this, "PianoFingerprint wake");
        }
        fillInfo(out);
        return kIOReturnSuccess;
    }
    {
        Lock lock(pinsLock_);
        sleepWakeEnabled_ = req.enabled != 0u;
        if (!sleepWakeEnabled_ && pdcWakeArmed_) disarmPdcWakeLocked();
    }
    fillInfo(out);
    return kIOReturnSuccess;
}

void PianoFingerprint::fillInfo(PianoFpInfo &out) {
    Lock lock(pinsLock_);
    if (powered_ && systemOn_ && !powerTransition_ && pins_.sample(io_)) IOLockWakeup(pinsLock_, &pins_, false);
    const auto qtee = qtee_.status();
    uint32_t state = PianoFpPollingIrq;
    if (powered_) state |= PianoFpPowered;
    if (sensorReady_) state |= PianoFpSensorReady;
    if (qtee.ready) state |= PianoFpQteeReady;
    if (qtee_.controller()) state |= PianoFpControllerReady;
    if (qtee_.faulted()) state |= PianoFpTransportFaulted;
    if (sleepWakeEnabled_) state |= PianoFpSleepWakeEnabled;
    if (pdcAttached_) state |= PianoFpPdcWakeReady;
    const uint32_t wakeCount = __atomic_load_n(&sleepWakeCount_, __ATOMIC_ACQUIRE);
    out = {PIANO_FP_ABI_VERSION, mode_, state, qtee.listenerMask, generation_, pins_.count, pins_.level, qtee_.controller(),
           PIANO_FP_IMAGE_MAX, PIANO_FP_PAYLOAD_MAX, qtee.scmStatus, qtee.qteeResult, qtee.callbackCount, qtee_.storageError(),
           powerError_, wakeCount};
}

void PianoFingerprint::publishStatus() {
    PianoFpInfo status;
    fillInfo(status);
    setProperty("PianoFingerprintState", status.state, 32);
    setProperty("PianoFingerprintGeneration", status.generation, 32);
    setProperty("PianoFingerprintListeners", status.listenerMask, 32);
    setProperty("PianoFingerprintPowerError", uint32_t(status.lastPowerError), 32);
    setProperty("PianoFingerprintScmStatus", uint32_t(status.lastScm), 32);
    setProperty("PianoFingerprintQteeResult", uint32_t(status.lastQtee), 32);
    setProperty("PianoFingerprintSleepWakeCount", status.sleepWakeCount, 32);
    char diag[224];
    snprintf(diag, sizeof(diag),
             "ver=0x%x init=(pdc=0x%x spi=0x%x tlmm=0x%x) arm=(io=%u sts=%u pdc=0x%x spi=0x%x tlmm=0x%x gpre=%u gpost=%u) act=(gicd=%u sts=%u io=%u pdc=0x%x)",
             pdcDiag_.ver, pdcDiag_.pdcInit, pdcDiag_.spiInit, pdcDiag_.tlmmInit,
             pdcDiag_.armIo, pdcDiag_.armSts, pdcDiag_.armPdc, pdcDiag_.armSpi, pdcDiag_.armTlmm,
             pdcDiag_.armGicdPre, pdcDiag_.armGicdPost,
             pdcDiag_.actGicd, pdcDiag_.actSts, pdcDiag_.actIo, pdcDiag_.actPdc);
    setProperty("PianoFingerprintPdcDiag", diag);
}

IOReturn PianoFingerprint::method(PianoFingerprintUserClient *client, uint32_t selector, const void *in, void *out) {
    if (selector == PianoFpIrqWait || selector == PianoFpIrqRearm)
        return irqMethod(client, selector, static_cast<const PianoFpIrqWaitRequest *>(in), *static_cast<PianoFpIrqStatus *>(out));

    Lock lock(sessionLock_);
    {
        Lock pins(pinsLock_);
        if (owner_ != client || stopping_) return kIOReturnOffline;
        if (selector != PianoFpGetInfo && selector != PianoFpConfigureStorage &&
            selector != PianoFpSetSleepWake && (!systemOn_ || powerTransition_))
            return kIOReturnNotReady;
    }
    IOReturn result = kIOReturnSuccess;
    switch (selector) {
        case PianoFpGetInfo:
            fillInfo(*static_cast<PianoFpInfo *>(out));
            return kIOReturnSuccess;
        case PianoFpReset:
            result = reset(*static_cast<const PianoFpResetRequest *>(in), *static_cast<PianoFpIrqStatus *>(out));
            break;
        case PianoFpQteeProbe:
            qtee_.probe();
            *static_cast<PianoFpQteeStatus *>(out) = qtee_.status();
            break;
        case PianoFpQteeInit:
            qtee_.init();
            *static_cast<PianoFpQteeStatus *>(out) = qtee_.status();
            break;
        case PianoFpLoadTa:
            if (!sensorReady_) return kIOReturnNotReady;
            result = qtee_.load(*static_cast<const PianoFpLoadRequest *>(in), *static_cast<PianoFpLoadResponse *>(out));
            break;
        case PianoFpSendRequest:
            if (!sensorReady_) return kIOReturnNotReady;
            result = qtee_.send(*static_cast<const PianoFpSendRequestData *>(in), *static_cast<PianoFpSendResponse *>(out));
            break;
        case PianoFpConfigureStorage:
            result = qtee_.configure(*static_cast<const PianoFpStorageConfig *>(in));
            *static_cast<PianoFpQteeStatus *>(out) = qtee_.status();
            break;
        case PianoFpSetSleepWake:
            result = setSleepWake(*static_cast<const PianoFpSleepWakeRequest *>(in), *static_cast<PianoFpInfo *>(out));
            break;
        default:
            return kIOReturnUnsupported;
    }
    publishStatus();
    return result;
}
