// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include "PianoFingerprintGpio.h"
#include "PianoFingerprintQtee.h"

class PianoFingerprintUserClient;

class PianoFingerprint : public IOService {
    OSDeclareDefaultStructors(PianoFingerprint)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setPowerState(unsigned long state, IOService *device) override;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                  void *param1, void *param2, void *param3, void *param4) override;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
    IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) override;

    void releaseClient(PianoFingerprintUserClient *);
    IOReturn method(PianoFingerprintUserClient *, uint32_t selector, const void *input, void *output);

private:
    struct PinIo {
        uintptr_t reset, irq;
        uint32_t readReset(uint32_t) const;
        uint32_t readIrq(uint32_t) const;
        void writeReset(uint32_t, uint32_t) const;
        void writeIrq(uint32_t, uint32_t) const;
        void sleepMs(uint32_t) const;
    };

    IOMemoryMap *resetMap_ = nullptr, *irqMap_ = nullptr;
    IOMemoryMap *pdcMap_ = nullptr, *pdcSpiCfgMap_ = nullptr, *gicdMap_ = nullptr;
    uintptr_t pdcVa_ = 0, pdcSpiCfgVa_ = 0, gicdVa_ = 0;
    IOLock *sessionLock_ = nullptr, *pinsLock_ = nullptr;
    thread_call_t powerCall_ = nullptr;
    PianoFingerprintUserClient *owner_ = nullptr; // updates hold both locks
    pianofp::GoodixPins pins_;
    PinIo io_ = {};
    pianofp::Qtee qtee_;
    uint32_t mode_ = 0, rail_ = 0, generation_ = 0;
    uint32_t sleepWakeCount_ = 0;
    int32_t powerError_ = 0;
    struct PdcDiag {
        uint32_t ver = 0, pdcInit = 0, spiInit = 0, tlmmInit = 0;
        uint32_t armIo = 0, armSts = 0, armPdc = 0, armSpi = 0, armTlmm = 0;
        uint32_t armGicdPre = 0, armGicdPost = 0;
        uint32_t actGicd = 0, actSts = 0, actIo = 0, actPdc = 0;
    } pdcDiag_ = {};
    bool powered_ = false, sensorReady_ = false, railVoted_ = false, pmJoined_ = false;
    bool systemOn_ = true, powerTransition_ = false, stopping_ = false;
    bool pdcAttached_ = false, pdcWakeArmed_ = false;
    bool sleepWakeEnabled_ = false, keptAcrossSleep_ = false;
    volatile bool pdcWakeFired_ = false;

    static void powerWorker(thread_call_param_t context, thread_call_param_t state);
    static void pdcWakeIsr(void *context);
    void initPdcWake();
    void armPdcWakeLocked();
    void disarmPdcWakeLocked();
    void applyPower(bool on);
    bool restoreSensor(bool pulse);
    void parkSensor();
    void publishStatus();
    void fillInfo(PianoFpInfo &);
    void fillIrq(PianoFpIrqStatus &, uint32_t flags = 0);
    IOReturn irqMethod(PianoFingerprintUserClient *, uint32_t selector, const PianoFpIrqWaitRequest *, PianoFpIrqStatus &);
    IOReturn reset(const PianoFpResetRequest &, PianoFpIrqStatus &);
    IOReturn setSleepWake(const PianoFpSleepWakeRequest &, PianoFpInfo &);
};

class PianoFingerprintUserClient : public IOUserClient {
    OSDeclareDefaultStructors(PianoFingerprintUserClient)

public:
    bool initWithTask(task_t, void *, UInt32, OSDictionary *) override;
    bool start(IOService *) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn clientDied() override;
    IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) override;

private:
    task_t task_ = nullptr;
    PianoFingerprint *service_ = nullptr;
};
