#include "HookManager.hpp"
#include "DspAudioEngineManager.hpp"
#include <Headers/kern_patcher.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/audio/IOAudioStream.h>
#include <IOKit/audio/IOAudioEngine.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <Headers/kern_mach.hpp>
#include <string.h>

NativeHdaOps HookManager::ops {};
HookManager::Status HookManager::routeStatus {};
DspAudioEngineManager *HookManager::currentManager = nullptr;

namespace {
constexpr const char *kConvertInputSymbol =
    "__ZN14AppleHDAEngine19convertInputSamplesEPKvPvjjPK20_IOAudioStreamFormatP13IOAudioStream";
constexpr const char *kInitHardwareSymbol =
    "__ZN19AppleHDAEngineInput12initHardwareEP9IOService";
constexpr const char *kStopHardwareSymbol =
    "__ZN19AppleHDAEngineInput12stopHardwareEP9IOService";
constexpr const char *kPerformStartSymbol =
    "__ZN14AppleHDAEngine23performAudioEngineStartEv";
constexpr const char *kPerformStopSymbol =
    "__ZN19AppleHDAEngineInput22performAudioEngineStopEv";
constexpr const char *kFormatChangeSymbol =
    "__ZN19AppleHDAEngineInput19performFormatChangeEP13IOAudioStreamPK20_IOAudioStreamFormatPK18_IOAudioSampleRate";
}

bool HookManager::install(KernelPatcher &patcher, size_t kextId,
                          mach_vm_address_t address, size_t size) {
    routeStatus.kextId = (uint32_t)kextId;
    routeStatus.kextSize = (uint32_t)size;
    routeStatus.kextAddr = address;

    // Diagnostic: resolve the data symbol directly. On kernel-collection boots the callback's
    // address/size range is not always a valid symbol search range.
    mach_vm_address_t solved = patcher.solveSymbol(kextId, kConvertInputSymbol);
    routeStatus.solveError = (uint32_t)patcher.getError();
    patcher.clearError();
    routeStatus.solveOk = solved != 0;
    routeStatus.solveAddr = solved;

    auto tryRoute = [&](KernelPatcher::RouteRequest &request) -> bool {
        bool ok = patcher.routeMultiple(kextId, &request, 1, address, size);
        uint32_t err = (uint32_t)patcher.getError();
        patcher.clearError();
        if (!ok) {
            ok = patcher.routeMultiple(kextId, &request, 1);
            err = (uint32_t)patcher.getError();
            patcher.clearError();
        }
        if (!ok) {
            ok = patcher.routeMultiple(kextId, &request, 1, 0, 0, true, true);
            err = (uint32_t)patcher.getError();
            patcher.clearError();
        }
        routeStatus.convertError = err;
        return ok;
    };

    bool convertOk = routeStatus.routeOk == 1;
    if (!convertOk) {
        KernelPatcher::RouteRequest request(kConvertInputSymbol, convertInputHook, ops.convertInputSamples);
        convertOk = tryRoute(request);
        routeStatus.routeOk = convertOk ? 1 : 2;
        IOLog("IntelSSTDMIC: Lilu hook convertInputSamples %s (err %u, solve %u/%u)\n",
              convertOk ? "installed" : "FAILED", routeStatus.convertError,
              routeStatus.solveOk, routeStatus.solveError);
    }

    if (!convertOk) {
        if (currentManager) currentManager->setNativeOps(&ops);
        return false;
    }

    auto routeLifecycle = [&](const char *symbol, auto hook, auto &original, uint32_t bit) {
        if (routeStatus.routeEngine & bit) return;
        KernelPatcher::RouteRequest request(symbol, hook, original);
        bool ok = tryRoute(request);
        if (ok) routeStatus.routeEngine |= bit;
        IOLog("IntelSSTDMIC: Lilu hook %s %s (err %u)\n", symbol,
              ok ? "installed" : "FAILED", routeStatus.convertError);
    };

    routeLifecycle(kInitHardwareSymbol, initHardwareHook, ops.initHardware, 1u << 0);
    routeLifecycle(kPerformStartSymbol, performStartHook, ops.performAudioEngineStart, 1u << 1);
    routeLifecycle(kPerformStopSymbol, performStopHook, ops.performAudioEngineStop, 1u << 2);
    routeLifecycle(kStopHardwareSymbol, stopHardwareHook, ops.stopHardware, 1u << 3);
    routeLifecycle(kFormatChangeSymbol, formatChangeHook, ops.performFormatChange, 1u << 4);

    if (currentManager) currentManager->setNativeOps(&ops);
    return true;
}

namespace {
template <typename T>
size_t getVtableSlot(T memberFn) {
    struct { uintptr_t ptr; ptrdiff_t adj; } mfp {};
    static_assert(sizeof(T) == sizeof(mfp), "Unexpected member function pointer size");
    memcpy(&mfp, &memberFn, sizeof(mfp));
    if ((mfp.ptr & 1u) == 0) return 0;
    return (mfp.ptr - 1u) / sizeof(uintptr_t);
}

thread_call_t vtablePollCall = nullptr;
uint32_t vtablePollTries = 0;

void vtablePollCallback(thread_call_param_t, thread_call_param_t) {
    HookManager::status().engineError |= (1u << 3);
    bool done = (HookManager::status().routeOk == 1);
    if (!done) {
        IORegistryEntry *selfEntry = nullptr;
        IORegistryIterator *iter = IORegistryIterator::iterateOver(
            gIOServicePlane, kIORegistryIterateRecursively);
        if (iter) {
            while (IORegistryEntry *entry = iter->getNextObject()) {
                const OSMetaClass *mc = entry->getMetaClass();
                const char *cn = mc ? mc->getClassName() : nullptr;
                if (!cn) continue;
                if (!selfEntry && strcmp(cn, "IntelSSTDMIC") == 0) {
                    selfEntry = entry;
                }
                IOService *svc = OSDynamicCast(IOService, entry);
                if (svc && svc->metaCast("IOAudioEngine")) {
                    OSString *desc = OSDynamicCast(OSString, entry->getProperty("IOAudioEngineDescription"));
                    const char *dstr = desc ? desc->getCStringNoCopy() : "";
                    if ((dstr && (strstr(dstr, "Microfone") || strstr(dstr, "Mic") ||
                                  strstr(dstr, "Built-in Microphone") ||
                                  strstr(dstr, "Built-in Input") ||
                                  strstr(dstr, "DevShortNameIMic"))) ||
                        (cn && strstr(cn, "AppleHDAEngineInput"))) {
                        HookManager::status().engineError |= (1u << 4);
                        if (HookManager::installVtable(svc)) {
                            done = true;
                        }
                    }
                }
            }
            if (selfEntry) {
                auto &st = HookManager::status();
                selfEntry->setProperty("HookEngineError", st.engineError, 32);
                selfEntry->setProperty("HookKextCb", st.kextCb, 32);
                selfEntry->setProperty("HookKextSize", st.kextSize, 32);
                selfEntry->setProperty("HookRouteOk", st.routeOk, 32);
                selfEntry->setProperty("HookRouteEngine", st.routeEngine, 32);
                selfEntry->setProperty("HookConvertError", st.convertError, 32);
                selfEntry->setProperty("HookSolveOk", st.solveOk, 32);
            }
            iter->release();
        }
    }
    if (!done && vtablePollTries < 180 && vtablePollCall) {
        vtablePollTries++;
        uint64_t deadline = 0;
        clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
        thread_call_enter_delayed(vtablePollCall, deadline);
    }
}
}

bool HookManager::installVtable(IOService *engine) {
    if (!engine || routeStatus.routeOk == 1) return true;

    uintptr_t **vptr = reinterpret_cast<uintptr_t **>(engine);
    uintptr_t *vtable = *vptr;
    if (!vtable) return false;

    using InitHwFn  = bool (IOAudioEngine::*)(IOService *);
    using StartFn   = IOReturn (IOAudioEngine::*)();
    using StopFn    = IOReturn (IOAudioEngine::*)();
    using ConvertFn = IOReturn (IOAudioEngine::*)(const void *, void *, UInt32, UInt32,
                                                  const IOAudioStreamFormat *, IOAudioStream *);
    using FormatFn  = IOReturn (IOAudioEngine::*)(IOAudioStream *, const IOAudioStreamFormat *,
                                                  const IOAudioSampleRate *);

    size_t sInit    = getVtableSlot<InitHwFn>(&IOAudioEngine::initHardware);
    size_t sStart   = getVtableSlot<StartFn>(&IOAudioEngine::performAudioEngineStart);
    size_t sStop    = getVtableSlot<StopFn>(&IOAudioEngine::performAudioEngineStop);
    size_t sConvert = getVtableSlot<ConvertFn>(&IOAudioEngine::convertInputSamples);
    size_t sFormat  = getVtableSlot<FormatFn>(&IOAudioEngine::performFormatChange);

    routeStatus.kextSize = static_cast<uint32_t>(sConvert);
    if (!sConvert || !sStart || !sStop) {
        routeStatus.engineError |= (1u << 5);
        return false;
    }

    routeStatus.kextCb++;
    routeStatus.kextAddr = reinterpret_cast<uint64_t>(vtable);

    if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS) {
        routeStatus.convertError = 99;
        return false;
    }

    ops.convertInputSamples = reinterpret_cast<decltype(ops.convertInputSamples)>(vtable[sConvert]);
    vtable[sConvert] = reinterpret_cast<uintptr_t>(&convertInputHook);
    routeStatus.solveOk = 1;
    routeStatus.solveError = 0;
    routeStatus.solveAddr = reinterpret_cast<uint64_t>(ops.convertInputSamples);
    routeStatus.routeOk = 1;

    if (sInit) {
        ops.initHardware = reinterpret_cast<decltype(ops.initHardware)>(vtable[sInit]);
        vtable[sInit] = reinterpret_cast<uintptr_t>(&initHardwareHook);
        routeStatus.routeEngine |= (1u << 0);
    }
    if (sStart) {
        ops.performAudioEngineStart = reinterpret_cast<decltype(ops.performAudioEngineStart)>(vtable[sStart]);
        vtable[sStart] = reinterpret_cast<uintptr_t>(&performStartHook);
        routeStatus.routeEngine |= (1u << 1);
    }
    if (sStop) {
        ops.performAudioEngineStop = reinterpret_cast<decltype(ops.performAudioEngineStop)>(vtable[sStop]);
        vtable[sStop] = reinterpret_cast<uintptr_t>(&performStopHook);
        routeStatus.routeEngine |= (1u << 2);
    }
    if (sFormat) {
        ops.performFormatChange = reinterpret_cast<decltype(ops.performFormatChange)>(vtable[sFormat]);
        vtable[sFormat] = reinterpret_cast<uintptr_t>(&formatChangeHook);
        routeStatus.routeEngine |= (1u << 4);
    }

    MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);

    if (currentManager) currentManager->setNativeOps(&ops);
    return true;
}

void HookManager::setManager(DspAudioEngineManager *m) {
    currentManager = m;
    if (m) {
        routeStatus.engineError |= (1u << 0);
        m->setNativeOps(&ops);
        if (routeStatus.arg == 1 && routeStatus.routeOk != 1 && !vtablePollCall) {
            routeStatus.engineError |= (1u << 1);
            vtablePollCall = thread_call_allocate(vtablePollCallback, nullptr);
            if (vtablePollCall) {
                routeStatus.engineError |= (1u << 2);
                uint64_t deadline = 0;
                clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
                thread_call_enter_delayed(vtablePollCall, deadline);
            }
        }
    }
}

// ---- static AppleHDA trampolines ----------------------------------------------------------

bool HookManager::initHardwareHook(IOService *self, IOService *provider) {
    if (currentManager) return currentManager->initHardware(self, provider);
    return ops.initHardware ? ops.initHardware(self, provider) : false;
}

IOReturn HookManager::performStartHook(IOService *self) {
    if (currentManager) return currentManager->performAudioEngineStart(self);
    return ops.performAudioEngineStart ? ops.performAudioEngineStart(self) : kIOReturnUnsupported;
}

IOReturn HookManager::performStopHook(IOService *self) {
    if (currentManager) return currentManager->performAudioEngineStop(self);
    return ops.performAudioEngineStop ? ops.performAudioEngineStop(self) : kIOReturnUnsupported;
}

void HookManager::stopHardwareHook(IOService *self, IOService *provider) {
    if (currentManager) currentManager->stopHardware(self, provider);
    else if (ops.stopHardware) ops.stopHardware(self, provider);
}

IOReturn HookManager::formatChangeHook(IOService *self, IOAudioStream *stream,
                                       const IOAudioStreamFormat *format,
                                       const IOAudioSampleRate *rate) {
    if (currentManager) return currentManager->performFormatChange(self, stream, format, rate);
    return ops.performFormatChange ? ops.performFormatChange(self, stream, format, rate)
                                   : kIOReturnUnsupported;
}

IOReturn HookManager::convertInputHook(IOService *self, const void *sampleBuf, void *destBuf,
                                       UInt32 firstFrame, UInt32 numFrames,
                                       const IOAudioStreamFormat *format, IOAudioStream *stream) {
    if (currentManager)
        return currentManager->convertInputSamples(self, sampleBuf, destBuf, firstFrame,
                                                   numFrames, format, stream);
    return ops.convertInputSamples
        ? ops.convertInputSamples(self, sampleBuf, destBuf, firstFrame, numFrames, format, stream)
        : kIOReturnUnsupported;
}
