// SPDX-License-Identifier: GPL-2.0-only
//
//  HD60Probe.cpp - DriverKit driver for the Elgato Game Capture HD60 Pro (YUAN MZ0380, PCI 12ab:0380).
//
//  At attach: map BAR0/BAR5, handshake with the card's firmware, bring up the MST3367 HDMI receiver.
//  On request from the player (HD60ProbeUserClient): register DMA buffers, start the card's H.264
//  encoder and audio capture, and deliver card events by MSI interrupt (or polling as a fallback).
//
//  Derived work. The mailbox protocol, buffer layout, capture start sequence and the MST3367
//  receiver bring-up (mstReset, mstInitRegs, mstHpd, mstCommitOutput, mode detection) are ported
//  from Wolffyx/hd60pro-linux-driver, in particular src/mz0380-mst3367.c (GPL-2.0), whose register
//  values come from Steven Toth's GPL hdcapm driver. This port is distributed under the GPL,
//  version 2 only; see LICENSE.
//
//  Register model (see NOTES.md; cross-checked against MZ0380.X64.SYS 1.1.0.177 and
//  https://github.com/Wolffyx/hd60pro-linux-driver, from which the receiver init is ported):
//
//  BAR0 (mailbox):  0x00 doorbell (0x800 fire, 0x400 event ack)
//                   0x04 opcode, 0x08.. params / reply words
//                   0x2c STATUS (0xaaaaaaaa = ok stamp, 0xdddddddd = boot stamp)
//                   0x30 EVENT (bit11 = command done, bits 0-7 video, 16-23 audio)
//                   0x40..0x4c frame tokens, 0x50 encoder slot status (write 0 to hand slots back)
//  BAR5 (config):   0x30/0x38 notify pointers (BAR0 bus addr + 0x04 / + 0x5f)
//                   0xdc interrupt flag (card sets 1, host acks with 2)
//
//  Only BAR0 offsets 0x04..0x5c are backed; reads at >= 0x60 stall ~200 ms each, so we never touch them.
//

#include <os/log.h>
#include <stdio.h>
#include <string.h>

#include <DriverKit/IOLib.h>
#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/IOUserClient.h>
#include <DriverKit/IOInterruptDispatchSource.h>
#include <DriverKit/IOTimerDispatchSource.h>
#include <DriverKit/IODispatchQueue.h>
#include <DriverKit/OSAction.h>
#include <time.h>
#include <DriverKit/IODMACommand.h>
#include <DriverKit/IOUserServer.h>
#include <DriverKit/OSCollections.h>
#include <PCIDriverKit/PCIDriverKit.h>

#include "HD60Probe.h"

#define LOG(fmt, ...) os_log(OS_LOG_DEFAULT, "HD60Probe: " fmt, ##__VA_ARGS__)

// ---- PCI config space ----
static constexpr uint64_t kCfgCommand = 0x04;
static constexpr uint64_t kCfgBAR0    = 0x10;
static constexpr uint16_t kCmdMemory     = 1 << 1;
static constexpr uint16_t kCmdBusMaster  = 1 << 2;
static constexpr uint16_t kCmdIntxDisable = 1 << 10;

// ---- BAR0 mailbox ----
static constexpr uint64_t kMbDoorbell = 0x00;
static constexpr uint64_t kMbOpcode   = 0x04;
static constexpr uint64_t kMbStatus   = 0x2c;
static constexpr uint64_t kMbEvent    = 0x30;
static constexpr uint32_t kMbFire     = 0x800;
static constexpr uint32_t kMbIntAck   = 0x400;
static constexpr uint32_t kStatusOk   = 0xaaaaaaaa;
static constexpr uint32_t kStatusBoot = 0xdddddddd;
static constexpr uint32_t kEventCmdDone = 1 << 11;

// ---- BAR5 config window ----
static constexpr uint64_t kCfgNotifyPtr0 = 0x30;
static constexpr uint64_t kCfgNotifyPtr1 = 0x38;
static constexpr uint64_t kCfgIntFlag    = 0xdc;
static constexpr uint32_t kCfgIntAckVal  = 2;

// ---- opcodes ----
static constexpr uint32_t kCmdInit            = 0x01;
static constexpr uint32_t kCmdGetBoardVersion = 0x0a;
static constexpr uint32_t kCmdStartStreaming  = 0x06;
static constexpr uint32_t kCmdStopStreaming   = 0x07;
static constexpr uint32_t kCmdSetVic          = 0x29;
static constexpr uint32_t kCmdSetAic          = 0x2a;
static constexpr uint32_t kCmdSetEnc          = 0x2d;
static constexpr uint32_t kCmdPostProc        = 0x31;
static constexpr uint32_t kH264SetBufSize     = 0x097f00;
static constexpr uint32_t kCmdGpioRead        = 0x14;
static constexpr uint32_t kCmdGpioSet        = 0x15;
static constexpr uint32_t kCmdGpioDir         = 0x17;
static constexpr uint32_t kCmdRegRead         = 0x1a;   // I2C proxy read
static constexpr uint32_t kCmdRegWrite        = 0x1b;   // I2C proxy write
static constexpr uint32_t kCmdSetBuf02        = 0x02;
static constexpr uint32_t kCmdSetBuf03        = 0x03;
static constexpr uint32_t kCmdSetBuf04        = 0x04;
static constexpr uint32_t kCmdSetBuf08        = 0x08;

// HDMI receiver (MST3367) as seen through the mailbox I2C proxy.
static constexpr uint8_t  kMstDev = 0x9c;

// Buffer sizes from the Windows driver (HD60 Pro branch).
static constexpr uint32_t kRawBufSize = 0x466000;

static constexpr uint64_t mbParam(unsigned i) { return 0x04 + i * 4; }

struct DmaBuf {
    IOBufferMemoryDescriptor *mem;
    IODMACommand             *cmd;
    uint8_t                  *va;
    uint64_t                  iova;
    uint32_t                  len;
};

struct HD60Probe_IVars {
    // Interrupt-driven event delivery (MSI). Falls back to polling if no interrupt arrives.
    IODispatchQueue          *queue;
    IOInterruptDispatchSource *irq;
    OSAction                 *irqAction;
    IOTimerDispatchSource    *timer;
    OSAction                 *timerAction;
    IOLock                   *lock;           // serialises mailbox use between the ISR, timer and user-client calls
    IOUserClient             *notifyClient;   // who receives event notifications
    OSAction                 *notifyAction;
    bool                      irqMode;
    uint64_t                  lastVideoNs;
    void        *streamOwner;
    uint32_t     quality;
    bool         streaming;
    bool         sigLost;
    unsigned     sigGood;
    bool         encAckPending;
    uint32_t     evSeq;
    DmaBuf       pool;
    IOService   *owner;
    IOPCIDevice *pci;
    uint8_t      bar0;      // memoryIndex for BAR0
    uint8_t      bar5;      // memoryIndex for BAR5
    uint32_t     bar0Bus;   // BAR0 address as the PCIe bus sees it
    bool         opened;
};

// ---------------------------------------------------------------------------

static uint32_t rd0(HD60Probe_IVars *iv, uint64_t off)
{
    uint32_t v = 0xffffffff;
    iv->pci->MemoryRead32(iv->bar0, off, &v);
    return v;
}

static void wr0(HD60Probe_IVars *iv, uint64_t off, uint32_t v)
{
    iv->pci->MemoryWrite32(iv->bar0, off, v);
}

static uint32_t rd5(HD60Probe_IVars *iv, uint64_t off)
{
    uint32_t v = 0xffffffff;
    iv->pci->MemoryRead32(iv->bar5, off, &v);
    return v;
}

static void wr5(HD60Probe_IVars *iv, uint64_t off, uint32_t v)
{
    iv->pci->MemoryWrite32(iv->bar5, off, v);
}

// Exact ack sequence from the Windows ISR (FUN_00011f20).
static void ackEvent(HD60Probe_IVars *iv)
{
    wr5(iv, kCfgIntFlag, kCfgIntAckVal);
    wr0(iv, kMbEvent, 0);
    wr0(iv, kMbDoorbell, kMbIntAck);
}

static uint64_t nowNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

// In interrupt mode every card event is pushed to the subscribed client as an async notification:
// [0]=1 event, [1]=sequence, [2]=EVENT word, [3..6]=tokens at BAR0 0x40/0x44/0x48/0x4c.
// Video completions also hand the encoder's slot back (enc_stat), which the polling path does on the next wait.
static void dispatchEvent(HD60Probe_IVars *iv, uint32_t ev, const uint32_t tok[4])
{
    if (!iv->irqMode)
        return;
    if (ev & 0xff) { wr0(iv, 0x50, 0); iv->lastVideoNs = nowNs(); }
    if (!iv->notifyClient || !iv->notifyAction)
        return;
    IOUserClientAsyncArgumentsArray data = {};
    data[0] = 1; data[1] = ++iv->evSeq; data[2] = ev;
    data[3] = tok[0]; data[4] = tok[1]; data[5] = tok[2]; data[6] = tok[3];
    iv->notifyClient->AsyncCompletion(iv->notifyAction, kIOReturnSuccess, data, 7);
}

static void notifyStatus(HD60Probe_IVars *iv, uint64_t status, uint64_t detail)
{
    if (!iv->notifyClient || !iv->notifyAction)
        return;
    IOUserClientAsyncArgumentsArray data = {};
    data[0] = status; data[7] = detail;
    iv->notifyClient->AsyncCompletion(iv->notifyAction, kIOReturnSuccess, data, 8);
}

// Read EVENT once; if something is pending, snapshot tokens, acknowledge it and dispatch it.
static uint32_t serviceEvent(HD60Probe_IVars *iv)
{
    uint32_t ev = rd0(iv, kMbEvent);
    if (!ev || ev == 0xffffffff)
        return ev;
    const uint32_t tok[4] = { rd0(iv, 0x40), rd0(iv, 0x44), rd0(iv, 0x48), rd0(iv, 0x4c) };
    ackEvent(iv);
    dispatchEvent(iv, ev, tok);
    return ev;
}

// Short (STATUS-completing) command, mirroring the proven Linux poll loop:
// poll quietly, ack only when EVENT is non-zero.
static bool sendCommand(HD60Probe_IVars *iv, uint32_t opcode,
                        const uint32_t *params, unsigned nparams,
                        unsigned timeoutMs, uint32_t *statusOut)
{
    if (nparams > 10)
        return false;
    // A full-width command overwrites STATUS (it is PARAM10), so it can only
    // complete via the EVENT bit11 path, exactly as in the Windows driver.
    const bool payloadInStatus = (nparams == 10);

    uint32_t stale = rd0(iv, kMbEvent);
    if ((stale && stale != 0xffffffff) || rd5(iv, kCfgIntFlag) == 1) {
        if (iv->irqMode) serviceEvent(iv);
        else { LOG("draining stale EVENT=%08x before op %02x", stale, opcode); ackEvent(iv); }
        if (rd5(iv, kCfgIntFlag) == 1) ackEvent(iv);
    }

    wr0(iv, kMbStatus, 0);
    wr0(iv, kMbOpcode, opcode);
    for (unsigned i = 0; i < nparams; i++)
        wr0(iv, mbParam(i + 1), params[i]);
    wr0(iv, kMbDoorbell, kMbFire);

    bool done = false;
    uint32_t status = 0;
    for (unsigned waited = 0; waited < timeoutMs; waited++) {
        if (!payloadInStatus)
            status = rd0(iv, kMbStatus);
        if (!payloadInStatus &&
            (status == kStatusOk ||
             ((status & 1) && status != kStatusBoot && status != 0xffffffff))) {
            done = true;
            break;
        }
        uint32_t event = iv->irqMode ? serviceEvent(iv) : rd0(iv, kMbEvent);
        if (event && event != 0xffffffff) {
            if (!iv->irqMode) ackEvent(iv);
            if (!iv->irqMode || (event & kEventCmdDone)) LOG("EVENT=%08x during op %02x, acked", event, opcode);
            if (event & kEventCmdDone) {
                done = true;
                break;
            }
        }
        IOSleep(1);
    }

    // Trailing completion event, if any.
    if (done) {
        for (unsigned i = 0; i < 10; i++) {
            uint32_t event = iv->irqMode ? serviceEvent(iv) : rd0(iv, kMbEvent);
            if (event && event != 0xffffffff) {
                if (!iv->irqMode) ackEvent(iv);
                if (event & kEventCmdDone)
                    break;
            } else if (rd5(iv, kCfgIntFlag) == 1) {
                ackEvent(iv);
                break;
            }
            IODelay(500);
        }
    }

    if (statusOut)
        *statusOut = status;
    return done;
}

static void cardHandshake(HD60Probe_IVars *iv)
{
    LOG("programming notify pointers: BAR5[30]=%08x BAR5[38]=%08x",
        iv->bar0Bus + 0x04, iv->bar0Bus + 0x5f);
    wr5(iv, kCfgNotifyPtr0, iv->bar0Bus + 0x04);
    wr5(iv, kCfgNotifyPtr1, iv->bar0Bus + 0x5f);
    ackEvent(iv);

    uint32_t status = 0;
    bool ok = false;
    unsigned attempt = 0;
    for (; attempt < 15 && !ok; attempt++) {     // ~10 s worst case
        ok = sendCommand(iv, kCmdInit, nullptr, 0, 600, &status);
        if (!ok)
            IOSleep(100);
    }
    if (!ok) {
        LOG("CMD_INIT: no answer after %u attempts, STATUS=%08x EVENT=%08x BAR5[dc]=%08x",
            attempt, status, rd0(iv, kMbEvent), rd5(iv, kCfgIntFlag));
        return;
    }
    LOG("CMD_INIT answered on attempt %u (STATUS=%08x)", attempt, status);

    const uint32_t params[2] = { 0, 0 };
    ok = false;
    for (attempt = 0; attempt < 10 && !ok; attempt++)
        ok = sendCommand(iv, kCmdGetBoardVersion, params, 2, 5000, &status);
    if (!ok) {
        LOG("GET_BOARD_VERSION: no answer (STATUS=%08x)", status);
        return;
    }
    IOSleep(100);   // version words can settle after completion
    LOG("RESULT: card is running firmware %u.%u (STATUS=%08x)",
        rd0(iv, mbParam(1)), rd0(iv, mbParam(2)), status);
}


// ---------------------------------------------------------------------------
// I2C access to the HDMI receiver (MST3367) through the card's mailbox proxy.
// ---------------------------------------------------------------------------

// The firmware's I2C proxy stores the result byte into PARAM3 (BAR0+0x10)
// AFTER completion, so pre-load a sentinel and wait for it to change.
// A NAK comes back as 0x00 (see Linux mz0380_periph_read).
static bool i2cRead(HD60Probe_IVars *iv, uint8_t chip, uint8_t reg, uint8_t *out)
{
    static const uint8_t sentinels[2] = { 0xa5, 0x5a };
    for (unsigned a = 0; a < 2; a++) {
        const uint32_t params[3] = { chip, reg, sentinels[a] };
        uint32_t status = 0;
        if (!sendCommand(iv, kCmdRegRead, params, 3, 1000, &status))
            return false;
        for (unsigned i = 0; i < 400; i++) {
            uint32_t v = rd0(iv, mbParam(3));
            if ((v & 0xff) != sentinels[a]) {
                *out = v & 0xff;
                return true;
            }
            IODelay(500);
        }
    }
    return false;
}

static bool i2cWrite(HD60Probe_IVars *iv, uint8_t chip, uint8_t reg, uint8_t val)
{
    const uint32_t params[3] = { chip, reg, val };
    uint32_t status = 0;
    return sendCommand(iv, kCmdRegWrite, params, 3, 1000, &status);
}

// ---------------------------------------------------------------------------
// HDMI receiver bring-up. Port of the sequence in
// Wolffyx/hd60pro-linux-driver (mz0380-mst3367.c), itself derived from hdcapm
// and cross-checked against the Windows driver: GPIO reset release, register
// init, hot-plug assert. GPL-2.0 material. (No EDID push: on this board the
// EDID is fixed, and writing to I2C 0xA0 wedges the receiver for the session.)
// ---------------------------------------------------------------------------

static constexpr unsigned kPinHpd = 1, kPinRxEnable = 3, kPinRxStrap = 8, kPinRxReset = 9;

static const uint8_t kCsc[31] = {
    0x40,
    0x08,0x02,0x03,0x65,0x7E,0x28, 0x78,0xB9,0x0B,0x65,0x79,0xD6,
    0x7F,0x45,0x01,0x27,0x08,0x02, 0x20,0x00,0x02,0x81,0x20,0x01,
    0x15,0x95,0x05,0x20,0xC0,0x08,
};

static bool gpioSet(HD60Probe_IVars *iv, unsigned pin, int level)
{
    const uint32_t p[2] = { 1u << pin, (uint32_t)(!!level) << pin };
    uint32_t st = 0;
    return sendCommand(iv, kCmdGpioSet, p, 2, 500, &st);
}

static bool gpioOutput(HD60Probe_IVars *iv, unsigned pin, bool invert)
{
    const uint32_t p[2] = { 1u << pin, invert ? 0u : (1u << pin) };
    uint32_t st = 0;
    return sendCommand(iv, kCmdGpioDir, p, 2, 500, &st);
}

static bool gpioGet(HD60Probe_IVars *iv, unsigned pin, uint32_t *level)
{
    const uint32_t p[1] = { 1u << pin };
    uint32_t st = 0;
    if (!sendCommand(iv, kCmdGpioRead, p, 1, 500, &st))
        return false;
    *level = !!(rd0(iv, 0x0c) & (1u << pin));
    return true;
}

#define TRY(expr) do { if (!(expr)) { LOG("bring-up: step failed at line %d: %s", __LINE__, #expr); return false; } } while (0)

static bool mw(HD60Probe_IVars *iv, uint8_t reg, uint8_t v) { return i2cWrite(iv, kMstDev, reg, v); }
static bool mb(HD60Probe_IVars *iv, uint8_t bank)           { return mw(iv, 0x00, bank); }
static bool mset(HD60Probe_IVars *iv, uint8_t reg, uint8_t mask)
{
    uint8_t v = 0;
    return i2cRead(iv, kMstDev, reg, &v) && mw(iv, reg, v | mask);
}
static bool mclr(HD60Probe_IVars *iv, uint8_t reg, uint8_t mask)
{
    uint8_t v = 0;
    return i2cRead(iv, kMstDev, reg, &v) && mw(iv, reg, v & ~mask);
}

static bool mstReset(HD60Probe_IVars *iv, bool invert)
{
    static const unsigned pins[] = { kPinHpd, kPinRxEnable, kPinRxStrap, kPinRxReset };
    for (unsigned pin : pins)
        TRY(gpioOutput(iv, pin, invert));
    TRY(gpioSet(iv, kPinRxEnable, 1));
    TRY(gpioSet(iv, kPinRxReset, 1));
    IOSleep(50);
    TRY(gpioSet(iv, kPinRxReset, 0));
    IOSleep(50);
    TRY(gpioSet(iv, kPinRxReset, 1));
    IOSleep(50);
    TRY(gpioSet(iv, kPinRxStrap, 0));      // Windows drives the strap low and leaves it
    IOSleep(50);
    return true;
}

static int mstAlive(HD60Probe_IVars *iv)
{
    if (!mb(iv, 0x00)) return -1;
    for (unsigned reg = 0x01; reg <= 0xf1; reg += 0x10) {
        uint8_t v = 0;
        if (!i2cRead(iv, kMstDev, reg, &v)) return -1;
        if (v) return 1;
    }
    return 0;
}

static bool mstInitRegs(HD60Probe_IVars *iv)
{
    TRY(mb(iv, 0));
    TRY(mw(iv, 0xb7, 0x02));                   // HPD off while configuring
    TRY(mw(iv, 0x13, 0x08));
    TRY(gpioSet(iv, kPinHpd, 1));              // pin is active low: high = deasserted

    // RxGeneralInit
    TRY(mw(iv, 0x41, 0x6f)); TRY(mw(iv, 0xb8, 0x00)); TRY(mw(iv, 0x64, 0x02));
    TRY(mw(iv, 0x65, 0xff)); TRY(mw(iv, 0x66, 0x00)); TRY(mw(iv, 0x67, 0x02));

    // RxTmdsInit
    TRY(mb(iv, 1));
    TRY(mw(iv, 0x0f, 0x02)); TRY(mw(iv, 0x16, 0x30)); TRY(mw(iv, 0x17, 0x00));
    TRY(mw(iv, 0x18, 0x00)); TRY(mw(iv, 0x19, 0x00)); TRY(mw(iv, 0x1a, 0x50));
    TRY(mclr(iv, 0x2a, 0x07)); TRY(mset(iv, 0x2a, 0x07));
    TRY(mb(iv, 2)); TRY(mw(iv, 0x08, 0x03));

    // RxHdcpInit
    TRY(mb(iv, 1));
    TRY(mw(iv, 0x24, 0x40)); TRY(mw(iv, 0x30, 0x80)); TRY(mw(iv, 0x31, 0x00)); TRY(mw(iv, 0x32, 0x00));

    // RxVideoInit
    TRY(mb(iv, 0));
    TRY(mw(iv, 0xb0, 0x14));
    TRY(mset(iv, 0xae, 0x04));
    TRY(mw(iv, 0xad, 0x05));
    TRY(mw(iv, 0xb1, 0xc0)); TRY(mw(iv, 0xb2, 0x00)); TRY(mw(iv, 0xb3, 0x00)); TRY(mw(iv, 0xb4, 0x55));

    // RxAudioInit
    TRY(mclr(iv, 0xb4, 0x03));
    TRY(mb(iv, 2));
    TRY(mw(iv, 0x01, 0x61)); TRY(mw(iv, 0x02, 0xf5)); TRY(mset(iv, 0x03, 0x02)); TRY(mw(iv, 0x04, 0x01));
    TRY(mw(iv, 0x05, 0x00)); TRY(mw(iv, 0x06, 0x08)); TRY(mw(iv, 0x1c, 0x1a)); TRY(mw(iv, 0x1d, 0x00));
    TRY(mw(iv, 0x1e, 0x00)); TRY(mw(iv, 0x1f, 0x00));
    TRY(mclr(iv, 0x25, 0xa2)); TRY(mset(iv, 0x25, 0xa2));
    TRY(mset(iv, 0x02, 0x80)); TRY(mset(iv, 0x07, 0x04));
    TRY(mw(iv, 0x17, 0xc0)); TRY(mw(iv, 0x19, 0xff)); TRY(mw(iv, 0x1a, 0xff)); TRY(mw(iv, 0x1b, 0xfc));
    TRY(mw(iv, 0x20, 0x00)); TRY(mclr(iv, 0x21, 0x03)); TRY(mw(iv, 0x22, 0x26)); TRY(mw(iv, 0x27, 0x00));
    TRY(mset(iv, 0x2e, 0xa1));

    // colour range
    TRY(mb(iv, 0));
    TRY(mw(iv, 0xab, 0x15)); TRY(mclr(iv, 0xac, 0x3f)); TRY(mset(iv, 0xac, 0x15));

    // RxSwitchSource - HDMI: HDCP block reset, HDMI block reset
    TRY(mw(iv, 0xb7, 0x02));
    TRY(mb(iv, 0)); TRY(mw(iv, 0xb8, 0x10)); TRY(mw(iv, 0xb8, 0x00)); IOSleep(20);
    TRY(mb(iv, 2)); TRY(mw(iv, 0x07, 0xf4)); TRY(mw(iv, 0x07, 0x04)); IOSleep(20);
    TRY(mb(iv, 0));
    TRY(mw(iv, 0x51, 0x89));
    TRY(mw(iv, 0xb7, 0x00));

    TRY(mw(iv, 0xe2, 0x80));                   // auto-position on while acquiring
    TRY(mw(iv, 0x1e, 0x11)); TRY(mw(iv, 0x1f, 0x01)); TRY(mw(iv, 0x73, 0x90)); TRY(mw(iv, 0xb5, 0x0c));

    // CSC
    TRY(mw(iv, 0x90, 0x15)); TRY(mw(iv, 0x91, 0x15));
    for (unsigned i = 0; i < sizeof(kCsc); i++)
        TRY(mw(iv, 0x92 + i, kCsc[i]));

    TRY(mw(iv, 0xb0, 0x20));                   // YUV422, 8-bit, external sync

    // RxHdmiInit
    TRY(mb(iv, 2));
    TRY(mclr(iv, 0x01, 0xf0)); TRY(mset(iv, 0x01, 0x60)); TRY(mset(iv, 0x04, 0x01));
    TRY(mw(iv, 0x06, 0x08)); TRY(mset(iv, 0x09, 0x20));
    TRY(mb(iv, 0));
    TRY(mclr(iv, 0x54, 0x10)); TRY(mset(iv, 0xac, 0x80)); TRY(mset(iv, 0x00, 0x80));
    TRY(mset(iv, 0xce, 0x80)); TRY(mclr(iv, 0xcf, 0x07)); TRY(mset(iv, 0xcf, 0x02)); TRY(mclr(iv, 0x00, 0x80));

    // HD60 Pro output-pin mapping
    TRY(mb(iv, 0x80));
    TRY(mclr(iv, 0xd0, 0x03)); TRY(mclr(iv, 0xcf, 0x80));
    TRY(mb(iv, 0));
    IOSleep(20);
    return true;
}

static bool mstHpd(HD60Probe_IVars *iv, bool on)
{
    TRY(mb(iv, 0));
    TRY(mw(iv, 0xb7, on ? 0x00 : 0x02));
    TRY(gpioOutput(iv, kPinHpd, false));
    TRY(gpioSet(iv, kPinHpd, !on));            // active low
    uint32_t level = 0;
    uint8_t b7 = 0;
    if (gpioGet(iv, kPinHpd, &level) && i2cRead(iv, kMstDev, 0xb7, &b7))
        LOG("HPD %s -> pin%u reads %u, BANK0[b7]=%02x", on ? "asserted" : "deasserted", kPinHpd, level, b7);
    return true;
}

static bool propBool(IOService *svc, const char *key, bool dflt);
static uint32_t propNum(IOService *svc, const char *key, uint32_t dflt);
// Poll R55 (mode detect) for up to totalMs; log every change and every failure.
static bool monitorLock(HD60Probe_IVars *iv, const char *label, unsigned totalMs)
{
    uint16_t last = 0xffff;
    for (unsigned t = 0; t < totalMs; t += 500) {
        uint8_t r55 = 0, b7 = 0;
        if (!mb(iv, 0)) { LOG("[%s] +%u ms: bank select failed", label, t); IOSleep(500); continue; }
        if (!i2cRead(iv, kMstDev, 0x55, &r55)) { LOG("[%s] +%u ms: R55 read failed", label, t); IOSleep(500); continue; }
        i2cRead(iv, kMstDev, 0xb7, &b7);
        uint16_t cur = (r55 << 8) | b7;
        if (cur != last) {
            LOG("[%s] +%u ms: R55=%02x B7=%02x%s", label, t, r55, b7, ((r55 & 0x1c) == 0x1c && r55 != 0xff) ? " LOCK" : "");
            last = cur;
        }
        if ((r55 & 0x1c) == 0x1c && r55 != 0xff)
            return true;
        IOSleep(500);
    }
    LOG("[%s] no lock after %u ms (last R55=%02x B7=%02x)", label, totalMs, last >> 8, last & 0xff);
    return false;
}

static bool receiverBringup(HD60Probe_IVars *iv)
{
    LOG("HDMI receiver bring-up");
    bool invert = false;
    TRY(mstReset(iv, invert));
    int alive = mstAlive(iv);
    if (alive < 0) { LOG("bring-up: mailbox error probing receiver"); return false; }
    if (!alive) {
        LOG("receiver silent after reset; retrying with opposite GPIO direction sense");
        invert = true;
        TRY(mstReset(iv, invert));
        alive = mstAlive(iv);
        if (alive <= 0) {
            LOG("receiver still silent under both senses: held in reset or unpowered; a Core X power cycle may restore the card's pin config");
            return false;
        }
        LOG("receiver answers with inverted GPIO direction sense");
    }
    LOG("receiver is alive after reset release");
    TRY(mstInitRegs(iv));
    LOG("register init applied");
    TRY(mstHpd(iv, false));
    IOSleep(100);
    TRY(mstHpd(iv, true));
    LOG("receiver brought up; hot-plug asserted");
    bool locked = monitorLock(iv, "bring-up", 3000);
    LOG("bring-up result: %s", locked ? "signal locked" : "no signal yet");
    return true;
}


// ---------------------------------------------------------------------------
// DMA buffers, mode detection and the receiver's output commit.
// ---------------------------------------------------------------------------

static bool allocBuf(HD60Probe_IVars *iv, DmaBuf *b, uint32_t size);
static bool registerBufs(HD60Probe_IVars *iv, uint32_t op, uint32_t ch, uint32_t size, const uint64_t iova[4]);


// Buffers are carved out of one big pool so that wherever the card really
// writes (the Linux notes mention an added offset), it lands in mapped memory.
static constexpr uint32_t kAudioBase = 0x6000000;    // Windows layout: 8 channels x 0x8000, four 0x2000 slots each
static constexpr uint32_t kRawStride = 0x470000, kRawBank1 = 0x2000000, kH264Base = 0x4000000, kH264Stride = 0x100000;
static constexpr uint32_t kPoolMinBytes = kAudioBase + 8 * 0x8000;              // end of the audio window
static constexpr uint32_t kPoolMinMB = (kPoolMinBytes + 0xfffff) >> 20;         // 97
static_assert(kRawBank1 + 3 * kRawStride + kRawBufSize <= kH264Base, "raw banks overlap the H.264 slots");
static_assert(kH264Base + 4 * kH264Stride <= kAudioBase, "H.264 slots overlap the audio window");

static bool regRawBanks(HD60Probe_IVars *iv)
{
    uint64_t a[4];
    for (unsigned g = 0; g < 2; g++) {
        for (unsigned k = 0; k < 4; k++) a[k] = iv->pool.iova + (g ? kRawBank1 : 0) + k * kRawStride;
        if (!registerBufs(iv, g ? kCmdSetBuf08 : kCmdSetBuf02, 0, kRawBufSize, a)) return false;
    }
    return true;
}

static bool regH264(HD60Probe_IVars *iv)
{
    uint64_t a[4];
    for (unsigned k = 0; k < 4; k++) a[k] = iv->pool.iova + kH264Base + k * kH264Stride;
    return registerBufs(iv, kCmdSetBuf04, 0, kH264SetBufSize, a);
}


// Post-lock output commit, as the Linux driver does after it recognises a mode
// (mst3367_set_auto_position(false) + mst3367_commit_digital_output): without
// it the receiver still outputs EXTERNAL sync (0xb0=0x20) and the card's video
// input never starts; embedded sync (0xb0 low bits 0x21) is required.
static bool mstCommitOutput(HD60Probe_IVars *iv)
{
    uint8_t r07 = 0, b0 = 0, b0new = 0, b2_48 = 0;
    TRY(mb(iv, 0));
    TRY(mw(iv, 0xe2, 0x00));                           // auto-position off
    TRY(mb(iv, 2));
    TRY(i2cRead(iv, kMstDev, 0x07, &r07));
    TRY(mw(iv, 0x07, r07 | 0x10));                     // pulse the timing latch
    TRY(mw(iv, 0x07, r07 & ~0x10));
    TRY(mb(iv, 0));
    TRY(mw(iv, 0xb2, 0x00));
    TRY(mset(iv, 0xab, 0x80));                         // freeze while retiming
    TRY(i2cRead(iv, kMstDev, 0xb0, &b0));
    b0new = (b0 & 0xc2) | (0x21 & 0x3d);
    TRY(mw(iv, 0xb0, b0new));
    TRY(mclr(iv, 0xab, 0x80));
    uint8_t rb = 0;
    i2cRead(iv, kMstDev, 0xb0, &rb);
    LOG("output commit: 0xb0 %02x -> %02x (reads back %02x), timing latch pulsed, auto-position off", b0, b0new, rb);

    // CSC control: convert only an RGB source (input colourspace from BANK2 0x48 bits 6:5)
    TRY(mb(iv, 2));
    TRY(i2cRead(iv, kMstDev, 0x48, &b2_48));
    TRY(mb(iv, 0));
    unsigned cs = (b2_48 & 0x60) >> 5;
    uint8_t want = (cs == 1 || cs == 2) ? 0x00 : 0x40;
    TRY(mw(iv, 0x92, want));
    LOG("CSC 0x92 = %02x (input colourspace %s, 0x48=%02x)", want, cs == 0 ? "RGB" : cs == 1 ? "YUV422" : cs == 2 ? "YUV444" : "undefined", b2_48);
    return true;
}

// Map receiver timing to a capture mode. Progressive only; the active height comes from the total line
// count (standard CEA/VESA timings), the width from the receiver's active-pixel counter.
static bool detectMode(HD60Probe_IVars *iv, uint32_t *w, uint32_t *h, uint32_t *fps, bool *lock)
{
    uint8_t r55 = 0, vh = 0, vl = 0, th = 0, tl = 0, ch = 0, cl = 0, r5f = 0, ha = 0, hb = 0;
    if (!mb(iv, 0) || !i2cRead(iv, kMstDev, 0x55, &r55)) return false;
    *lock = ((r55 & 0x1c) == 0x1c) && r55 != 0xff;
    i2cRead(iv, kMstDev, 0x59, &vh); i2cRead(iv, kMstDev, 0x5a, &vl);
    i2cRead(iv, kMstDev, 0x5b, &th); i2cRead(iv, kMstDev, 0x5c, &tl);
    i2cRead(iv, kMstDev, 0x6a, &ch); i2cRead(iv, kMstDev, 0x6b, &cl);
    i2cRead(iv, kMstDev, 0x5f, &r5f);
    if (mb(iv, 2)) { i2cRead(iv, kMstDev, 0x28, &ha); i2cRead(iv, kMstDev, 0x29, &hb); }
    mb(iv, 0);
    const unsigned vtot = ((th << 8) | tl) & 0x7ff, htot = ((ch << 8) | cl) & 0xfff;
    const unsigned vp = (((vh & 0x3f) << 8) | vl), hact = (hb << 8) | ha;
    const unsigned hz = vp ? (1250000u / vp + 5) / 10 : 0;     // Linux formula: vperiod counter -> Hz
    LOG("mode probe: R55=%02x htotal=%u vtotal=%u hactive=%u vperiod=%u -> %u Hz, R5F=%02x", r55, htot, vtot, hact, vp, hz, r5f);
    *fps = hz;
    if (r5f & 0x08) { LOG("interlaced sources are not supported"); return false; }
    static const struct { unsigned vtotal, height, width; } modes[] = {
        { 1125, 1080, 1920 },   // 1080p 24/25/30/50/60
        { 750,  720,  1280 },   // 720p 50/60
        { 1066, 1024, 1280 },   // SXGA
        { 806,  768,  1024 },   // XGA
        { 628,  600,  800  },   // SVGA
        { 625,  576,  720  },   // 576p
        { 525,  480,  720  },   // 480p / VGA (width from hactive)
    };
    for (const auto &m : modes) {
        if (vtot + 3 < m.vtotal || vtot > m.vtotal + 3) continue;
        *h = m.height;
        *w = (hact >= 320 && hact <= 1920) ? (hact & ~1u) : m.width;
        if (hz < 23 || hz > 62) { LOG("refresh %u Hz outside 23-62 Hz", hz); return false; }
        return true;
    }
    LOG("unrecognised timing (vtotal %u)", vtot);
    return false;
}

static void setBusMaster(HD60Probe_IVars *iv, bool on)
{
    uint16_t cmd = 0;
    iv->pci->ConfigurationRead16(kCfgCommand, &cmd);
    cmd = on ? (cmd | kCmdBusMaster) : (cmd & ~kCmdBusMaster);
    iv->pci->ConfigurationWrite16(kCfgCommand, cmd);
    LOG("bus mastering %s (PCI command %04x)", on ? "ON" : "off", cmd);
}

// ---------------------------------------------------------------------------
// Continuous streaming for the player app. The driver only keeps the card
// running and acknowledges its events; the app reads the H.264 slots straight
// out of the shared pool and decodes them.
// ---------------------------------------------------------------------------

static void streamStop(HD60Probe_IVars *iv)
{
    if (!iv->streaming)
        return;
    uint32_t all = 0xffffffff, st = 0;
    sendCommand(iv, kCmdStopStreaming, &all, 1, 0, &st);
    IOSleep(500);
    for (unsigned i = 0; i < 20; i++) {
        uint32_t ev = rd0(iv, kMbEvent);
        if (ev && ev != 0xffffffff) ackEvent(iv);
        IOSleep(25);
    }
    iv->streaming = false;
    iv->irqMode = false;            // the sources themselves are disabled by the caller, outside the lock
    setBusMaster(iv, false);
    LOG("stream stopped");
}

static bool streamStart(HD60Probe_IVars *iv, uint64_t *out)
{
    if (iv->streaming) { LOG("stream already running"); return false; }
    setBusMaster(iv, true);
    uint32_t w = 0, h = 0, fps = 0;
    bool lock = false;
    if (!detectMode(iv, &w, &h, &fps, &lock) || !lock) {
        LOG("stream start aborted: need a locked, progressive, recognised source (lock=%d w=%u h=%u fps=%u)", lock, w, h, fps);
        setBusMaster(iv, false);
        return false;
    }
    // Windows picks encoder binary 7 above 30 fps and 6 at or below (vcm: fw 6 also selects YUY2 output).
    const uint32_t fw = fps > 30 ? 7u : 6u;
    if (!mstCommitOutput(iv)) { LOG("stream start aborted: output commit failed"); setBusMaster(iv, false); return false; }
    IOSleep(500);

    // Every registered buffer must lie inside the pool: the audio window (the highest) ends at kPoolMinBytes.
    uint32_t poolMB = propNum(iv->owner, "HD60ProbePoolMB", 128);
    if (poolMB < kPoolMinMB || poolMB > 1024) {
        LOG("HD60ProbePoolMB %u is outside %u-1024; using 128", poolMB, kPoolMinMB);
        poolMB = 128;
    }
    if (!iv->pool.mem && !allocBuf(iv, &iv->pool, poolMB << 20)) {
        LOG("pool allocation failed"); setBusMaster(iv, false); return false;
    }
    memset(iv->pool.va, 0xA5, iv->pool.len);

    uint32_t all = 0xffffffff, st = 0;
    sendCommand(iv, kCmdStopStreaming, &all, 1, 0, &st);
    IOSleep(1900);
    { uint32_t ev = rd0(iv, kMbEvent); if (ev && ev != 0xffffffff) ackEvent(iv); }

    if (!regRawBanks(iv) || !regH264(iv)) { LOG("buffer registration failed"); setBusMaster(iv, false); return false; }

    const uint32_t vic[9] = { (fps << 8) | (fw << 16) | (6u << 24), (h << 16) | w, 0, 0x02010101, 0,
                              (h << 16) | w, 1, 0, 0x80800000 };
    bool ok = sendCommand(iv, kCmdSetVic, vic, 9, 2000, &st);
    LOG("SET_VIC fw=%u %ux%u@%u -> %s", fw, w, h, fps, ok ? "done" : "TIMEOUT");
    bool spawned = ok;
    if (ok) ok = regH264(iv);
    if (ok) {   // audio window, as the Windows driver registers it: op 0x03, channels 0..7
        for (unsigned ch = 0; ch < 8; ch++) {
            uint64_t a[4];
            for (unsigned k = 0; k < 4; k++) a[k] = iv->pool.iova + kAudioBase + ch * 0x8000ull + k * 0x2000ull;
            if (!registerBufs(iv, kCmdSetBuf03, ch, 0x2000, a)) LOG("audio window ch %u registration failed (video unaffected)", ch);
        }
    }
    if (ok) {
        wr0(iv, 0x50, 0);
        // Audio layout (Linux M246 / Windows): cmd+4 = audio index 0, cmd+5 = channel count, cmd+6 = bits.
        const uint32_t aic[4] = { 0u | (2u << 8) | (16u << 16), 48000, 256u | (4u << 16), 1u | (1u << 8) };
        ok = sendCommand(iv, kCmdSetAic, aic, 4, 2000, &st);
        LOG("SET_AIC (audio layout) -> %s", ok ? "done" : "TIMEOUT");
    }
    for (unsigned sub = 0; ok && sub < 2; sub++) {
        const uint32_t gop = sub ? 30 : 32, br = sub ? 4000000 : 12u * 1024 * 1024;
        const uint32_t enc[10] = { 0x3fff, (gop << 24) | (fps << 16) | (sub << 8), sub ? 24u : (iv->quality ? iv->quality : 24u), br, 0, 0, 0, 0, 0, 0 };
        ok = sendCommand(iv, kCmdSetEnc, enc, 10, 5000, &st);
        LOG("SET_ENC %s (quality %u, bitrate %u) -> %s", sub ? "sub" : "main", enc[2], br, ok ? "done" : "TIMEOUT");
    }
    if (ok) {
        const uint32_t post[5] = { 0x00, (fps << 8), 1u | (1u << 16), 0, 0 };   // no raw preview frames
        ok = sendCommand(iv, kCmdPostProc, post, 5, 5000, &st);
        LOG("SET_PREVIEW_PARAMS -> %s", ok ? "done" : "TIMEOUT");
    }
    if (!ok) {
        if (spawned) { iv->streaming = true; streamStop(iv); } else setBusMaster(iv, false);
        return false;
    }
    wr0(iv, 0x40, 0xa5a5a5a5); wr0(iv, 0x44, 0xa5a5a5a5); wr0(iv, 0x48, 0xa5a5a5a5); wr0(iv, 0x4c, 0xa5a5a5a5);
    iv->evSeq = 0;
    iv->lastVideoNs = nowNs();
    if (iv->irq && iv->notifyAction && propBool(iv->owner, "HD60UseInterrupts", true)) {   // events by MSI from here on
        iv->irqMode = true;
        iv->irq->SetEnable(true);
    }
    sendCommand(iv, kCmdStartStreaming, nullptr, 0, 0, &st);
    iv->streaming = true;
    iv->sigLost = false;
    iv->sigGood = 0;
    iv->encAckPending = false;
    out[0] = 1; out[1] = w; out[2] = h; out[3] = fps;
    out[4] = iv->pool.len; out[5] = kH264Base; out[6] = kH264Stride; out[7] = kH264SetBufSize;
    out[8] = kAudioBase;
    LOG("streaming started %ux%u@%u", w, h, fps);
    return true;
}

// Receiver lock check while no frames arrive. Returns 0 (no change), 4 (signal lost) or 5 (signal restored).
static uint64_t signalCheck(HD60Probe_IVars *iv, uint64_t *r55out)
{
    uint8_t r55 = 0;
    if (!mb(iv, 0) || !i2cRead(iv, kMstDev, 0x55, &r55))
        return 0;
    *r55out = r55;
    const bool locked = ((r55 & 0x1c) == 0x1c) && r55 != 0xff;
    if (!locked) {
        iv->sigGood = 0;
        if (!iv->sigLost) {
            iv->sigLost = true;
            mw(iv, 0xe2, 0x80);                    // auto-position back on so it can re-acquire
            LOG("signal LOST (R55=%02x)", r55);
            return 4;
        }
    } else if (iv->sigLost) {
        if (++iv->sigGood >= 3) {                  // stable for ~300 ms
            iv->sigLost = false; iv->sigGood = 0;
            mstCommitOutput(iv);                   // latch pulse + embedded sync again
            LOG("signal RESTORED (R55=%02x), output re-committed", r55);
            return 5;
        }
    }
    return 0;
}

// Wait for the next card event, acknowledge it, and report it. out[0]: 1 event, 0 timeout, 3 link down.
static void streamWait(HD60Probe_IVars *iv, uint64_t timeoutMs, uint64_t *out)
{
    memset(out, 0, 16 * sizeof(uint64_t));
    // The caller has finished with the previous event's frame: hand the slot back to the card.
    // (Without this the encoder writes one bitstream and then skips every later frame.)
    if (iv->encAckPending) { wr0(iv, 0x50, 0); iv->encAckPending = false; }
    for (uint64_t t = 0; t <= timeoutMs; t++) {
        uint32_t ev = rd0(iv, kMbEvent);
        if (ev == 0xffffffff) { out[0] = 3; return; }
        if (ev) {
            out[2] = ev;
            out[3] = rd0(iv, 0x40); out[4] = rd0(iv, 0x44); out[5] = rd0(iv, 0x48); out[6] = rd0(iv, 0x4c);
            ackEvent(iv);
            out[0] = 1; out[1] = ++iv->evSeq;
            iv->encAckPending = true;
            return;
        }
        if (t < timeoutMs) IOSleep(1);
    }

    // Idle for the whole timeout: check the receiver. out[0]: 4 signal lost, 5 signal restored.
    uint64_t r55 = 0;
    out[0] = signalCheck(iv, &r55);
    out[7] = r55;
}


// ---------------------------------------------------------------------------
// EDID, read-only. The card's EDID lives in a small microcontroller at I2C 0x66 (8-bit), reached through
// mailbox opcode 0x20 (generic I2C transfer: word = dev | dir<<8 | len<<16, up to 32 data bytes).
// Protocol from the Windows driver's ReadEDID: send ab 03 12 34 5c, expect reply 51 10 35; then for each
// 16-byte block send 55 <offset> and read 16 bytes; leave with ab 03 cc <off> 5c (reply 51 10 31) and 00 00.
// ---------------------------------------------------------------------------

static constexpr uint32_t kCmdI2cXfer = 0x20;
static constexpr uint8_t  kEdidMcu = 0x66;

static bool mcuWrite(HD60Probe_IVars *iv, const uint8_t *buf, uint32_t len)
{
    uint32_t p[9] = {};
    p[0] = kEdidMcu | (0u << 8) | (len << 16);
    memcpy(&p[1], buf, len);
    uint32_t st = 0;
    return sendCommand(iv, kCmdI2cXfer, p, 9, 100, &st);
}

static bool mcuRead(HD60Probe_IVars *iv, uint8_t *buf, uint32_t len)
{
    const uint32_t p[1] = { kEdidMcu | (1u << 8) | (len << 16) };
    uint32_t st = 0;
    if (!sendCommand(iv, kCmdI2cXfer, p, 1, 100, &st))
        return false;
    uint32_t w[8];
    for (unsigned i = 0; i < 8; i++) w[i] = rd0(iv, mbParam(2 + i));
    memcpy(buf, w, len);
    return true;
}

static bool mcuHandshake(HD60Probe_IVars *iv, const uint8_t cmd[3], uint8_t expectLast, unsigned tries)
{
    const uint8_t pkt[5] = { 0xab, 0x03, cmd[0], cmd[1], cmd[2] };
    if (!mcuWrite(iv, pkt, 5)) { LOG("EDID mcu: write failed"); return false; }
    IOSleep(150);
    for (unsigned i = 0; i < tries; i++) {
        uint8_t r[4] = {};
        if (mcuRead(iv, r, 3)) {
            LOG("EDID mcu reply %02x %02x %02x", r[0], r[1], r[2]);
            if (r[0] == 0x51 && r[1] == 0x10 && r[2] == expectLast) return true;
        }
        IOSleep(100);
    }
    return false;
}

static bool readEdid(HD60Probe_IVars *iv, uint8_t edid[256])
{
    memset(edid, 0, 256);
    const uint8_t enter[3] = { 0x12, 0x34, 0x5c };
    if (!mcuHandshake(iv, enter, 0x35, 10)) { LOG("EDID mcu did not enter read mode"); return false; }
    IOSleep(100);
    bool ok = true;
    for (unsigned off = 0; off < 256; off += 16) {
        const uint8_t req[2] = { 0x55, (uint8_t)off };
        if (!mcuWrite(iv, req, 2) || !mcuRead(iv, edid + off, 16)) { ok = false; break; }
    }
    const uint8_t leave[3] = { 0xcc, 0xf0, 0x5c };
    if (!mcuHandshake(iv, leave, 0x31, 3)) LOG("EDID mcu did not confirm leaving read mode");
    const uint8_t zero[2] = { 0, 0 };
    mcuWrite(iv, zero, 2);
    unsigned sum = 0;
    for (unsigned i = 0; i < 128; i++) sum += edid[i];
    LOG("EDID read %s: header %02x %02x %02x %02x, block-0 checksum %s", ok ? "done" : "FAILED",
        edid[0], edid[1], edid[2], edid[3], (sum & 0xff) == 0 ? "valid" : "INVALID");
    return ok;
}

// ---------------------------------------------------------------------------
// Buffer allocation (one contiguous IOVA range each) and registration with the card.
// ---------------------------------------------------------------------------

static bool allocBuf(HD60Probe_IVars *iv, DmaBuf *b, uint32_t size)
{
    kern_return_t ret = IOBufferMemoryDescriptor::Create(kIOMemoryDirectionInOut, size, 16384, &b->mem);
    if (ret != kIOReturnSuccess || !b->mem) {
        LOG("IOBufferMemoryDescriptor::Create(0x%x) failed 0x%x", size, ret);
        return false;
    }
    b->mem->SetLength(size);
    IOAddressSegment range = {};
    b->mem->GetAddressRange(&range);
    b->va = reinterpret_cast<uint8_t *>(range.address);
    b->len = size;
    memset(b->va, 0xA5, size);

    IODMACommandSpecification spec = {};
    spec.options = kIODMACommandSpecificationNoOptions;
    spec.maxAddressBits = 32;           // the card is given 32-bit addresses, as Windows does
    ret = IODMACommand::Create(iv->pci, kIODMACommandCreateNoOptions, &spec, &b->cmd);
    if (ret != kIOReturnSuccess) {
        LOG("IODMACommand::Create failed 0x%x", ret);
        return false;
    }
    uint64_t flags = 0;
    uint32_t nseg = 32;
    IOAddressSegment segs[32] = {};
    ret = b->cmd->PrepareForDMA(kIODMACommandPrepareForDMANoOptions, b->mem, 0, size, &flags, &nseg, segs);
    if (ret != kIOReturnSuccess) {
        LOG("PrepareForDMA(0x%x) failed 0x%x", size, ret);
        return false;
    }
    if (nseg != 1 || segs[0].length < size) {
        LOG("buffer 0x%x mapped as %u segments (first len 0x%llx); the card needs one contiguous range",
            size, nseg, segs[0].length);
        return false;
    }
    b->iova = segs[0].address;
    return true;
}

static void freeBufs(HD60Probe_IVars *iv)
{
    if (iv->pool.cmd) {
        iv->pool.cmd->CompleteDMA(kIODMACommandCompleteDMANoOptions);
        OSSafeReleaseNULL(iv->pool.cmd);
    }
    OSSafeReleaseNULL(iv->pool.mem);
    iv->pool.va = nullptr;
}

// op, channel, size, then four {hi, lo} IOVA pairs: opcode + 10 params.
static bool registerBufs(HD60Probe_IVars *iv, uint32_t op, uint32_t ch, uint32_t size, const uint64_t iova[4])
{
    const uint32_t params[10] = {
        ch, size,
        (uint32_t)(iova[0] >> 32), (uint32_t)iova[0],
        (uint32_t)(iova[1] >> 32), (uint32_t)iova[1],
        (uint32_t)(iova[2] >> 32), (uint32_t)iova[2],
        (uint32_t)(iova[3] >> 32), (uint32_t)iova[3],
    };
    uint32_t status = 0;
    bool ok = sendCommand(iv, op, params, 10, 5000, &status);
    uint32_t result = rd0(iv, 0x08);
    LOG("SET_BUF op %02x ch %u size %06x iova %llx %llx %llx %llx -> %s (result word %08x)",
        op, ch, size, iova[0], iova[1], iova[2], iova[3], ok ? "done" : "TIMEOUT", result);
    return ok;
}

static uint32_t propNum(IOService *svc, const char *key, uint32_t dflt)
{
    OSDictionary *props = nullptr;
    uint32_t val = dflt;
    if (svc->CopyProperties(&props) == kIOReturnSuccess && props) {
        OSNumber *n = OSDynamicCast(OSNumber, props->getObject(key));
        if (n) val = n->unsigned32BitValue();
        props->release();
    }
    return val;
}

static bool propBool(IOService *svc, const char *key, bool dflt)
{
    OSDictionary *props = nullptr;
    bool val = dflt;
    if (svc->CopyProperties(&props) == kIOReturnSuccess && props) {
        OSObject *o = props->getObject(key);
        if (o == kOSBooleanFalse) val = false;
        else if (o == kOSBooleanTrue) val = true;
        props->release();
    }
    return val;
}

// ---------------------------------------------------------------------------

bool HD60Probe::init()
{
    if (!super::init())
        return false;
    ivars = IONewZero(HD60Probe_IVars, 1);
    return ivars != nullptr;
}

kern_return_t IMPL(HD60Probe, Start)
{
    kern_return_t ret = Start(provider, SUPERDISPATCH);
    if (ret != kIOReturnSuccess) {
        LOG("super::Start failed 0x%x", ret);
        return ret;
    }

    ivars->owner = this;
    ivars->pci = OSDynamicCast(IOPCIDevice, provider);
    if (!ivars->pci) {
        LOG("provider is not an IOPCIDevice");
        return kIOReturnNoDevice;
    }
    ivars->pci->retain();

    ret = ivars->pci->Open(this, 0);
    if (ret != kIOReturnSuccess) {
        LOG("Open failed 0x%x", ret);
        return ret;
    }
    ivars->opened = true;

    ivars->lock = IOLockAlloc();
    CopyDispatchQueue(kIOServiceDefaultQueueName, &ivars->queue);
    {   // MSI is the only interrupt type DriverKit offers for PCI devices.
        kern_return_t r = ivars->pci->ConfigureInterrupts(kIOInterruptTypePCIMessaged, 1, 1, 0);
        LOG("ConfigureInterrupts(MSI) -> 0x%x", r);
        int index = -1;
        for (uint32_t i = 0; i < 4; i++) {
            uint64_t type = 0;
            if (IOInterruptDispatchSource::GetInterruptType(ivars->pci, i, &type) != kIOReturnSuccess) continue;
            LOG("interrupt index %u type 0x%llx", i, type);
            if (index < 0 && (type & kIOInterruptTypePCIMessaged)) index = (int)i;
        }
        if (r == kIOReturnSuccess && index >= 0 &&
            IOInterruptDispatchSource::Create(ivars->pci, (uint32_t)index, ivars->queue, &ivars->irq) == kIOReturnSuccess &&
            CreateActionInterruptOccurred(0, &ivars->irqAction) == kIOReturnSuccess) {
            ivars->irq->SetHandler(ivars->irqAction);
            ivars->irq->SetEnable(false);
            LOG("MSI source ready on index %d (enabled only while streaming)", index);
        } else {
            OSSafeReleaseNULL(ivars->irq);
            LOG("no MSI source; event delivery will poll");
        }
        if (IOTimerDispatchSource::Create(ivars->queue, &ivars->timer) == kIOReturnSuccess &&
            CreateActionTimerOccurred(0, &ivars->timerAction) == kIOReturnSuccess) {
            ivars->timer->SetHandler(ivars->timerAction);
        } else {
            OSSafeReleaseNULL(ivars->timer);
        }
    }

    uint32_t id = 0, subsys = 0;
    ivars->pci->ConfigurationRead32(0x00, &id);
    ivars->pci->ConfigurationRead32(0x2c, &subsys);
    LOG("attached: id %08x subsys %08x", id, subsys);

    uint8_t memIdx = 0, type = 0;
    uint64_t size = 0;
    ret = ivars->pci->GetBARInfo(0, &memIdx, &size, &type);
    if (ret != kIOReturnSuccess) {
        LOG("GetBARInfo(0) failed 0x%x", ret);
        return ret;
    }
    ivars->bar0 = memIdx;
    LOG("BAR0: memoryIndex %u size 0x%llx type %u", memIdx, size, type);

    ret = ivars->pci->GetBARInfo(5, &memIdx, &size, &type);
    if (ret != kIOReturnSuccess) {
        LOG("GetBARInfo(5) failed 0x%x", ret);
        return ret;
    }
    ivars->bar5 = memIdx;
    LOG("BAR5: memoryIndex %u size 0x%llx type %u", memIdx, size, type);

    uint32_t barLo = 0, barHi = 0;
    ivars->pci->ConfigurationRead32(kCfgBAR0, &barLo);
    if ((barLo & 0x6) == 0x4)                 // 64-bit BAR
        ivars->pci->ConfigurationRead32(kCfgBAR0 + 4, &barHi);
    ivars->bar0Bus = barLo & ~0xfu;
    LOG("BAR0 bus address 0x%08x%08x", barHi, ivars->bar0Bus);
    if (barHi) {
        LOG("BAR0 is above 4 GiB on the bus; the card's notify pointers are 32-bit, handshake will likely fail");
    }

    // Memory space + bus master on (Linux needed bus mastering for the post-boot mailbox).
    // INTx off: DriverKit only offers MSI, configured above and enabled only while streaming.
    uint16_t cmd = 0;
    ivars->pci->ConfigurationRead16(kCfgCommand, &cmd);
    ivars->pci->ConfigurationWrite16(kCfgCommand,
                                     cmd | kCmdMemory | kCmdBusMaster | kCmdIntxDisable);
    LOG("PCI command %04x -> %04x", cmd,
        cmd | kCmdMemory | kCmdBusMaster | kCmdIntxDisable);

    cardHandshake(ivars);
    receiverBringup(ivars);

    // Leave the card quiet: bus mastering off again until DMA exists.
    ivars->pci->ConfigurationWrite16(kCfgCommand, (cmd | kCmdMemory | kCmdIntxDisable) & ~kCmdBusMaster);

    RegisterService();
    LOG("ready");
    return kIOReturnSuccess;
}

kern_return_t IMPL(HD60Probe, Stop)
{
    LOG("Stop");
    if (ivars->lock) IOLockLock(ivars->lock);
    streamStop(ivars);
    if (ivars->lock) IOLockUnlock(ivars->lock);
    if (ivars->irq) { ivars->irq->Cancel(nullptr); }
    if (ivars->timer) { ivars->timer->Cancel(nullptr); }
    freeBufs(ivars);
    if (ivars->pci && ivars->opened) {
        ivars->pci->Close(this, 0);
        ivars->opened = false;
    }
    return Stop(provider, SUPERDISPATCH);
}

void HD60Probe::free()
{
    if (ivars) {
        OSSafeReleaseNULL(ivars->irq);
        OSSafeReleaseNULL(ivars->irqAction);
        OSSafeReleaseNULL(ivars->timer);
        OSSafeReleaseNULL(ivars->timerAction);
        OSSafeReleaseNULL(ivars->notifyAction);
        OSSafeReleaseNULL(ivars->queue);
        if (ivars->lock) { IOLockFree(ivars->lock); ivars->lock = nullptr; }
        OSSafeReleaseNULL(ivars->pci);
    }
    IOSafeDeleteNULL(ivars, HD60Probe_IVars, 1);
    super::free();
}

kern_return_t IMPL(HD60Probe, NewUserClient)
{
    IOService *client = nullptr;
    kern_return_t ret = Create(this, "UserClientProperties", &client);
    if (ret != kIOReturnSuccess) {
        LOG("NewUserClient: Create failed 0x%x", ret);
        return ret;
    }
    *userClient = OSDynamicCast(IOUserClient, client);
    if (!*userClient) {
        client->release();
        return kIOReturnError;
    }
    return kIOReturnSuccess;
}

IOBufferMemoryDescriptor *HD60Probe::GetPool()
{
    return ivars->pool.mem;
}


// Receiver diagnostics: BANK1 0x00-0x3f and BANK2 0x00-0x3f, packed as bytes into out[0..15].
static void receiverDiag(HD60Probe_IVars *iv, uint64_t *out)
{
    uint8_t regs[128] = {};
    for (unsigned bank = 1; bank <= 2; bank++) {
        if (!mb(iv, bank)) continue;
        for (unsigned r = 0; r < 0x40; r++) {
            uint8_t v = 0;
            if (i2cRead(iv, kMstDev, r, &v)) regs[(bank - 1) * 64 + r] = v;
        }
    }
    mb(iv, 0);
    for (unsigned i = 0; i < 16; i++) {
        uint64_t w = 0;
        for (unsigned b = 0; b < 8; b++) w |= (uint64_t)regs[i * 8 + b] << (8 * b);
        out[i] = w;
    }
}

// op 1 start, 2 stop, 3 wait for one event (timeoutMs), 4 receiver diagnostics.
static void armTimer(HD60Probe_IVars *iv)
{
    if (iv->timer)
        iv->timer->WakeAtTime(kIOTimerClockUptimeRaw, nowNs() + 200ull * 1000 * 1000, 20ull * 1000 * 1000);
}

// Never block here: whoever holds the lock may be waiting for this handler to finish (disabling the source
// waits for in-flight handlers). If the mailbox is busy, the holder services events itself, and the 200 ms
// timer picks up anything left behind.
void IMPL(HD60Probe, InterruptOccurred)
{
    if (!IOLockTryLock(ivars->lock))
        return;
    if (ivars->irqMode)
        serviceEvent(ivars);
    IOLockUnlock(ivars->lock);
}

// Every 200 ms while streaming by interrupt: if no frame has arrived for 150 ms, check the receiver lock.
void IMPL(HD60Probe, TimerOccurred)
{
    IOLockLock(ivars->lock);
    const bool active = ivars->streaming && ivars->irqMode;
    if (active) serviceEvent(ivars);                 // anything the interrupt handler had to skip
    if (active && nowNs() - ivars->lastVideoNs > 150ull * 1000 * 1000) {
        uint64_t r55 = 0;
        uint64_t st = signalCheck(ivars, &r55);
        if (st) notifyStatus(ivars, st, r55);
    }
    IOLockUnlock(ivars->lock);
    if (active) armTimer(ivars);
}

kern_return_t HD60Probe::SetNotify(IOUserClient *client, OSAction *action)
{
    IOLockLock(ivars->lock);
    if (action && ((ivars->notifyClient && ivars->notifyClient != client) ||
                   (ivars->streaming && ivars->streamOwner != (void *)client))) {
        // Another client already receives the events or runs the stream: do not let a second one take them over.
        IOLockUnlock(ivars->lock);
        LOG("event subscription refused: another client controls the card");
        return kIOReturnBusy;
    }
    if (action) {
        action->retain();
        OSSafeReleaseNULL(ivars->notifyAction);
        ivars->notifyAction = action;
        ivars->notifyClient = client;
    } else if (ivars->notifyClient == client) {
        OSSafeReleaseNULL(ivars->notifyAction);
        ivars->notifyClient = nullptr;
    }
    IOLockUnlock(ivars->lock);
    return kIOReturnSuccess;
}

kern_return_t HD60Probe::ReadEdid(uint8_t *buf)
{
    // Only some board revisions carry the EDID microcontroller. The Windows driver probes for it only when the
    // subsystem vendor's low byte is 0xfa with subsystem ID 7, or the low byte is one of six OEM values; other
    // boards (e.g. the original HD60 Pro, 1cfa:0003) have a fixed EDID that the host cannot read or change.
    uint32_t sub = 0;
    ivars->pci->ConfigurationRead32(0x2c, &sub);
    const uint8_t vlo = sub & 0xff;
    const uint16_t sid = sub >> 16;
    const bool hasMcu = (vlo == 0xfa && sid == 7) || vlo == 0x57 || vlo == 0x67 || vlo == 0xc7 ||
                        vlo == 0x58 || vlo == 0x68 || vlo == 0xc8;
    if (!hasMcu) {
        LOG("EDID: this board (subsystem %04x:%04x) has no EDID microcontroller; its EDID is fixed", sub & 0xffff, sid);
        return kIOReturnUnsupported;
    }
    IOLockLock(ivars->lock);
    bool ok = readEdid(ivars, buf);
    IOLockUnlock(ivars->lock);
    return ok ? kIOReturnSuccess : kIOReturnIOError;
}

kern_return_t HD60Probe::StreamControl(uint32_t op, uint64_t timeoutMs, uint64_t *out, void *owner)
{
    memset(out, 0, 16 * sizeof(uint64_t));
    if (op == 1) {
        // Start under the lock, then (unlocked, so the interrupt handler can run) check that MSI is really
        // being delivered; otherwise fall back to polling (selector 3).
        IOLockLock(ivars->lock);
        if (ivars->notifyClient && (void *)ivars->notifyClient != owner) {
            // Events would go to the subscribed client, not to this one: only that client may start.
            IOLockUnlock(ivars->lock);
            LOG("stream start refused: another client is subscribed to events");
            return kIOReturnBusy;
        }
        if (timeoutMs >= 1 && timeoutMs <= 51) ivars->quality = (uint32_t)timeoutMs;
        uint64_t before = 0, t = 0;
        if (ivars->irq) ivars->irq->GetLastInterrupt(&before, &t);
        bool ok = streamStart(ivars, out);
        if (ok) ivars->streamOwner = owner;
        IOLockUnlock(ivars->lock);
        if (!ok) return kIOReturnError;
        if (ivars->irqMode) {
            IOSleep(1500);
            uint64_t after = 0;
            ivars->irq->GetLastInterrupt(&after, &t);
            IOLockLock(ivars->lock);
            const bool fallBack = (after == before);
            if (fallBack) {
                LOG("no MSI interrupts arrived after start: falling back to polling");
                ivars->irqMode = false;
            } else {
                LOG("MSI interrupts working (%llu in 1.5 s)", after - before);
                armTimer(ivars);
            }
            IOLockUnlock(ivars->lock);
            if (fallBack) ivars->irq->SetEnable(false);
        }
        out[9] = ivars->irqMode ? 1 : 0;
        return kIOReturnSuccess;
    }
    IOLockLock(ivars->lock);
    kern_return_t ret = StreamControlLocked(op, timeoutMs, out, owner);
    const bool stopped = !ivars->streaming;
    IOLockUnlock(ivars->lock);
    if (stopped) {                  // must not be done under the lock: disabling waits for in-flight handlers
        if (ivars->irq) ivars->irq->SetEnable(false);
        if (ivars->timer) ivars->timer->SetEnable(false);
    }
    return ret;
}

kern_return_t HD60Probe::StreamControlLocked(uint32_t op, uint64_t timeoutMs, uint64_t *out, void *owner)
{
    switch (op) {
    case 5: {   // live quality change: timeoutMs carries the new quantizer
        if (!ivars->streaming || timeoutMs < 1 || timeoutMs > 51) return kIOReturnBadArgument;
        if (owner != ivars->streamOwner) return kIOReturnExclusiveAccess;   // only the client that started the stream
        ivars->quality = (uint32_t)timeoutMs;
        const uint32_t enc[10] = { 0x3fff, (32u << 24) | (60u << 16), ivars->quality, 12u * 1024 * 1024, 0, 0, 0, 0, 0, 0 };
        uint32_t st = 0;
        bool ok = sendCommand(ivars, kCmdSetEnc, enc, 10, 5000, &st);
        LOG("live SET_ENC quality %u -> %s", ivars->quality, ok ? "done" : "TIMEOUT");
        out[0] = ok ? 1 : 0;
        return ok ? kIOReturnSuccess : kIOReturnError;
    }
    case 2:   // only the client that started the stream may stop it
        if (ivars->streaming && ivars->streamOwner != owner) { out[0] = 2; return kIOReturnSuccess; }
        streamStop(ivars); ivars->streamOwner = nullptr; out[0] = 1; return kIOReturnSuccess;
    case 3:
        if (!ivars->streaming) return kIOReturnNotReady;
        if (owner != ivars->streamOwner) return kIOReturnExclusiveAccess;   // waiting acks events: owner only
        if (ivars->irqMode) return kIOReturnUnsupported;     // events arrive as notifications instead
        streamWait(ivars, timeoutMs > 5000 ? 5000 : timeoutMs, out);
        return kIOReturnSuccess;
    case 4:
        receiverDiag(ivars, out);
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}

