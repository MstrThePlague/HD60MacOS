// SPDX-License-Identifier: GPL-2.0-only
//
//  HD60ProbeUserClient.cpp
//
//  Selectors: 1 start streaming (input: quantizer), 2 stop, 3 wait for one event (polling fallback),
//  4 receiver register dump, 5 set quantizer live, 6 read EDID (boards with the EDID controller),
//  7 subscribe to event notifications (async). Client memory type 0: the frame/audio pool.
//
//  Only one client controls the card: once a client has subscribed (7) or started the stream (1),
//  selectors 1, 2, 3, 5 and 7 from any other client are refused (or, for 2, ignored). Selectors 4
//  and 6 and the pool mapping stay open so hd60view can run diagnostics next to the player.
//  Opening the user client at all requires the userclient-access entitlement for this dext.
//

#include <os/log.h>
#include <string.h>

#include <DriverKit/IOLib.h>
#include <DriverKit/IOUserServer.h>
#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/OSCollections.h>
#include <DriverKit/OSData.h>
#include <DriverKit/OSAction.h>

#include "HD60Probe.h"
#include "HD60ProbeUserClient.h"

#define UCLOG(fmt, ...) os_log(OS_LOG_DEFAULT, "HD60Probe: " fmt, ##__VA_ARGS__)

struct HD60ProbeUserClient_IVars {
    HD60Probe *drv;
};

bool HD60ProbeUserClient::init()
{
    if (!super::init())
        return false;
    ivars = IONewZero(HD60ProbeUserClient_IVars, 1);
    return ivars != nullptr;
}

kern_return_t IMPL(HD60ProbeUserClient, Start)
{
    kern_return_t ret = Start(provider, SUPERDISPATCH);
    if (ret != kIOReturnSuccess)
        return ret;
    ivars->drv = OSDynamicCast(HD60Probe, provider);
    if (!ivars->drv)
        return kIOReturnBadArgument;
    ivars->drv->retain();
    UCLOG("user client attached");
    return kIOReturnSuccess;
}

kern_return_t IMPL(HD60ProbeUserClient, Stop)
{
    if (ivars->drv) {   // never leave the card streaming with nobody acknowledging its events
        uint64_t out[16];
        ivars->drv->StreamControl(2, 0, out, this);
        ivars->drv->SetNotify(this, nullptr);
    }
    OSSafeReleaseNULL(ivars->drv);
    return Stop(provider, SUPERDISPATCH);
}

void HD60ProbeUserClient::free()
{
    IOSafeDeleteNULL(ivars, HD60ProbeUserClient_IVars, 1);
    super::free();
}

kern_return_t HD60ProbeUserClient::ExternalMethod(uint64_t selector, IOUserClientMethodArguments *arguments,
                                                  const IOUserClientMethodDispatch *dispatch,
                                                  OSObject *target, void *reference)
{
    if (!ivars->drv || !arguments)
        return kIOReturnBadArgument;
    if (selector <= 5 && (arguments->scalarOutputCount < 16 || !arguments->scalarOutput))
        return kIOReturnBadArgument;

    uint64_t out[16] = {};
    kern_return_t ret;
    switch (selector) {
    case 1:   // start continuous streaming
    case 2:   // stop streaming
    case 3:   // wait for one card event; scalarInput[0] = timeout in ms
    case 4:   // receiver diagnostics (register dump packed as bytes)
    case 5: { // live quality change; scalarInput[0] = quantizer (selector 1 also takes an initial value)
        uint64_t timeout = ((selector == 3 || selector == 5 || selector == 1) && arguments->scalarInputCount >= 1) ? arguments->scalarInput[0] : 0;
        ret = ivars->drv->StreamControl((uint32_t)selector, timeout, out, this);
        break;
    }
    case 6: {   // read the card's EDID (256 bytes as structure output)
        uint8_t edid[256];
        ret = ivars->drv->ReadEdid(edid);
        if (ret == kIOReturnSuccess) arguments->structureOutput = OSData::withBytes(edid, sizeof(edid));
        break;
    }
    case 7:     // subscribe to event notifications (IOConnectCallAsyncScalarMethod)
        if (!arguments->completion) return kIOReturnBadArgument;
        ret = ivars->drv->SetNotify(this, arguments->completion);
        break;
    default:
        return kIOReturnUnsupported;
    }
    if (arguments->scalarOutput && arguments->scalarOutputCount >= 16) {
        memcpy(arguments->scalarOutput, out, sizeof(out));
        arguments->scalarOutputCount = 16;
    }
    return ret;
}

kern_return_t IMPL(HD60ProbeUserClient, CopyClientMemoryForType)
{
    if (type != 0 || !ivars->drv)
        return kIOReturnBadArgument;
    IOBufferMemoryDescriptor *pool = ivars->drv->GetPool();
    if (!pool)
        return kIOReturnNotReady;
    pool->retain();
    *memory = pool;
    *options = 0;
    return kIOReturnSuccess;
}
