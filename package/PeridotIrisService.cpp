/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F387_IRIS_UC: Native PeridotIris IOService + PeridotIrisUserClient
 * Exposes SM8635 Qualcomm Iris VPU30 H.264 hardware decoder to userspace
 * VideoToolbox hook (PeridotVideoFix.mm) via zero-copy IOSurface SMMU mapping.
 */
#include "PeridotIris.h"
#include "PeridotIrisAbi.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <stdint.h>
#include <string.h>

class PeridotIris;
static PeridotIris *gPeridotIrisService = nullptr;

class PeridotIris : public IOService {
    OSDeclareDefaultStructors(PeridotIris)

public:
    bool startService() {
        setName(PERIDOT_IRIS_SERVICE_NAME);
        setProperty("IOClass", PERIDOT_IRIS_SERVICE_NAME);
        setProperty("IOUserClientClass", "PeridotIrisUserClient");
        /* Least-privilege multimedia allowlist only (never "*"). */
        setProperty("NativeSandboxGrantProcess", "mediaserverd,mediaplaybackd,VTDecoderXPCService");
        setProperty("PeridotIrisABI", PERIDOT_IRIS_ABI_VERSION, 32);
        __atomic_store_n(&gPeridotIrisService, this, __ATOMIC_RELEASE);
        registerService();
        return true;
    }
};

OSDefineMetaClassAndStructors(PeridotIris, IOService)

class PeridotIrisUserClient : public IOUserClient {
    OSDeclareDefaultStructors(PeridotIrisUserClient)

public:
    PeridotIris *owner = nullptr;
    task_t clientTask = nullptr;

    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) {
            return false;
        }
        clientTask = owningTask;
        return true;
    }

    bool start(IOService *provider) override {
        if (!IOUserClient::start(provider)) return false;
        PeridotIris *svc = __atomic_load_n(&gPeridotIrisService, __ATOMIC_ACQUIRE);
        if (!svc || provider != static_cast<IOService *>(svc)) return false;
        owner = svc;
        owner->retain();
        return true;
    }

    IOReturn clientClose(void) override {
        peridot_iris_uc_close_owner(this);
        if (owner) {
            owner->release();
            owner = nullptr;
        }
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn clientDied(void) override {
        return clientClose();
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch * /*dispatch*/,
                            OSObject * /*target*/, void * /*reference*/) override {
        if (!owner || !args) return kIOReturnNotOpen;

        switch (selector) {
        case PeridotIrisSelGetInfo: {
            if (!args->structureOutput || args->structureOutputSize < sizeof(PeridotIrisInfoOut)) {
                return kIOReturnBadArgument;
            }
            PeridotIrisInfoOut out;
            bzero(&out, sizeof(out));
            peridot_iris_uc_get_info(&out);
            memcpy(args->structureOutput, &out, sizeof(out));
            args->structureOutputSize = sizeof(out);
            return kIOReturnSuccess;
        }

        case PeridotIrisSelOpenSession: {
            if (!args->structureInput || args->structureInputSize < sizeof(PeridotIrisOpenIn) ||
                !args->structureOutput || args->structureOutputSize < sizeof(PeridotIrisOpenOut)) {
                return kIOReturnBadArgument;
            }
            PeridotIrisOpenIn in;
            PeridotIrisOpenOut out;
            memcpy(&in, args->structureInput, sizeof(in));
            bzero(&out, sizeof(out));
            (void)peridot_iris_uc_open_session(this, &in, &out);
            memcpy(args->structureOutput, &out, sizeof(out));
            args->structureOutputSize = sizeof(out);
            return kIOReturnSuccess;
        }

        case PeridotIrisSelRegisterOutput: {
            if (!args->structureInput || args->structureInputSize < sizeof(PeridotIrisRegOutIn)) {
                return kIOReturnBadArgument;
            }
            PeridotIrisRegOutIn in;
            memcpy(&in, args->structureInput, sizeof(in));
            int32_t rc = peridot_iris_uc_register_output(this, clientTask, &in);
            return (rc == 0) ? kIOReturnSuccess : kIOReturnError;
        }

        case PeridotIrisSelSubmitAndPoll: {
            if (!args->structureInput || args->structureInputSize < sizeof(PeridotIrisSubmitIn) ||
                !args->structureOutput || args->structureOutputSize < sizeof(PeridotIrisSubmitOut)) {
                return kIOReturnBadArgument;
            }
            PeridotIrisSubmitIn in;
            PeridotIrisSubmitOut out;
            memcpy(&in, args->structureInput, sizeof(in));
            bzero(&out, sizeof(out));
            (void)peridot_iris_uc_submit_and_poll(this, clientTask, &in, &out);
            memcpy(args->structureOutput, &out, sizeof(out));
            args->structureOutputSize = sizeof(out);
            return kIOReturnSuccess;
        }

        case PeridotIrisSelRequeueOutput: {
            if (args->scalarInputCount < 2u || !args->scalarInput) {
                return kIOReturnBadArgument;
            }
            uint32_t sid    = static_cast<uint32_t>(args->scalarInput[0]);
            uint32_t slotId = static_cast<uint32_t>(args->scalarInput[1]);
            int32_t rc = peridot_iris_uc_requeue_output(this, sid, slotId);
            return (rc == 0) ? kIOReturnSuccess : kIOReturnError;
        }

        case PeridotIrisSelDrainFlush: {
            if (args->scalarInputCount < 2u || !args->scalarInput ||
                !args->structureOutput || args->structureOutputSize < sizeof(PeridotIrisSubmitOut)) {
                return kIOReturnBadArgument;
            }
            uint32_t sid  = static_cast<uint32_t>(args->scalarInput[0]);
            uint32_t mode = static_cast<uint32_t>(args->scalarInput[1]);
            PeridotIrisSubmitOut out;
            bzero(&out, sizeof(out));
            (void)peridot_iris_uc_drain_flush(this, sid, mode, &out);
            memcpy(args->structureOutput, &out, sizeof(out));
            args->structureOutputSize = sizeof(out);
            return kIOReturnSuccess;
        }

        case PeridotIrisSelCloseSession: {
            if (args->scalarInputCount < 1u || !args->scalarInput) {
                return kIOReturnBadArgument;
            }
            uint32_t sid = static_cast<uint32_t>(args->scalarInput[0]);
            int32_t rc = peridot_iris_uc_close_session(this, sid);
            return (rc == 0) ? kIOReturnSuccess : kIOReturnError;
        }

        case PeridotIrisSelUserLog: {
            if (!args->structureInput || args->structureInputSize < 2u) {
                return kIOReturnBadArgument;
            }
            char tmp[192];
            size_t n = args->structureInputSize;
            if (n >= sizeof(tmp)) n = sizeof(tmp) - 1u;
            memcpy(tmp, args->structureInput, n);
            tmp[n] = '\0';
            peridot_iris_uc_user_log(tmp);
            return kIOReturnSuccess;
        }

        default:
            return kIOReturnUnsupported;
        }
    }
};

OSDefineMetaClassAndStructors(PeridotIrisUserClient, IOUserClient)

extern "C" void peridot_iris_service_start(void) {
    PeridotIris *svc = new PeridotIris;
    if (!svc || !svc->init() || !svc->attach(IOService::getPlatform())) {
        if (svc) svc->release();
        return;
    }
    if (!svc->startService()) {
        svc->detach(IOService::getPlatform());
        svc->release();
        return;
    }
    svc->release();
}
