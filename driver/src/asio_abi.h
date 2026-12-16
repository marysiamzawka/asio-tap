// Minimal ASIO 2 ABI (driver interface, structs, constants), written from the public
// interface layout so we don't depend on the Steinberg SDK sources. Windows only.
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <unknwn.h>

using ASIOBool = long;
using ASIOError = long;
using ASIOSampleRate = double;
using ASIOSampleType = long;

constexpr ASIOBool ASIOFalse = 0;
constexpr ASIOBool ASIOTrue = 1;

enum : long {
    ASE_OK = 0,
    ASE_SUCCESS = 0x3f4847a0,
    ASE_NotPresent = -1000,
    ASE_HWMalfunction = -999,
    ASE_InvalidParameter = -998,
    ASE_InvalidMode = -997,
    ASE_SPNotAdvancing = -996,
    ASE_NoClock = -995,
    ASE_NoMemory = -994,
};

enum : long {
    ASIOSTInt16MSB = 0,
    ASIOSTInt24MSB = 1,
    ASIOSTInt32MSB = 2,
    ASIOSTFloat32MSB = 3,
    ASIOSTFloat64MSB = 4,
    ASIOSTInt32MSB16 = 8,
    ASIOSTInt32MSB18 = 9,
    ASIOSTInt32MSB20 = 10,
    ASIOSTInt32MSB24 = 11,
    ASIOSTInt16LSB = 16,
    ASIOSTInt24LSB = 17,
    ASIOSTInt32LSB = 18,
    ASIOSTFloat32LSB = 19,
    ASIOSTFloat64LSB = 20,
    ASIOSTInt32LSB16 = 24,
    ASIOSTInt32LSB18 = 25,
    ASIOSTInt32LSB20 = 26,
    ASIOSTInt32LSB24 = 27,
};

// asioMessage selectors
enum : long {
    kAsioSelectorSupported = 1,
    kAsioEngineVersion = 2,
    kAsioResetRequest = 3,
    kAsioBufferSizeChange = 4,
    kAsioResyncRequest = 5,
    kAsioLatenciesChanged = 6,
    kAsioSupportsTimeInfo = 7,
    kAsioSupportsTimeCode = 8,
};

struct ASIOSamples { unsigned long hi, lo; };
struct ASIOTimeStamp { unsigned long hi, lo; };

struct ASIOClockSource {
    long index;
    long associatedChannel;
    long associatedGroup;
    ASIOBool isCurrentSource;
    char name[32];
};

struct ASIOChannelInfo {
    long channel;
    ASIOBool isInput;
    ASIOBool isActive;
    long channelGroup;
    ASIOSampleType type;
    char name[32];
};

struct ASIOBufferInfo {
    ASIOBool isInput;
    long channelNum;
    void *buffers[2];
};

struct ASIOTime; // only ever passed through by pointer

struct ASIOCallbacks {
    void (*bufferSwitch)(long doubleBufferIndex, ASIOBool directProcess);
    void (*sampleRateDidChange)(ASIOSampleRate sRate);
    long (*asioMessage)(long selector, long value, void *message, double *opt);
    ASIOTime *(*bufferSwitchTimeInfo)(ASIOTime *params, long doubleBufferIndex, ASIOBool directProcess);
};

// The driver COM interface. Hosts request it with IID == the driver's CLSID.
// __thiscall is explicit so a future x86 build matches what MSVC-built drivers use.
struct IASIO : public IUnknown {
    virtual ASIOBool __thiscall init(void *sysHandle) = 0;
    virtual void __thiscall getDriverName(char *name) = 0;
    virtual long __thiscall getDriverVersion() = 0;
    virtual void __thiscall getErrorMessage(char *string) = 0;
    virtual ASIOError __thiscall start() = 0;
    virtual ASIOError __thiscall stop() = 0;
    virtual ASIOError __thiscall getChannels(long *numInputChannels, long *numOutputChannels) = 0;
    virtual ASIOError __thiscall getLatencies(long *inputLatency, long *outputLatency) = 0;
    virtual ASIOError __thiscall getBufferSize(long *minSize, long *maxSize, long *preferredSize,
                                               long *granularity) = 0;
    virtual ASIOError __thiscall canSampleRate(ASIOSampleRate sampleRate) = 0;
    virtual ASIOError __thiscall getSampleRate(ASIOSampleRate *sampleRate) = 0;
    virtual ASIOError __thiscall setSampleRate(ASIOSampleRate sampleRate) = 0;
    virtual ASIOError __thiscall getClockSources(ASIOClockSource *clocks, long *numSources) = 0;
    virtual ASIOError __thiscall setClockSource(long reference) = 0;
    virtual ASIOError __thiscall getSamplePosition(ASIOSamples *sPos, ASIOTimeStamp *tStamp) = 0;
    virtual ASIOError __thiscall getChannelInfo(ASIOChannelInfo *info) = 0;
    virtual ASIOError __thiscall createBuffers(ASIOBufferInfo *bufferInfos, long numChannels, long bufferSize,
                                               ASIOCallbacks *callbacks) = 0;
    virtual ASIOError __thiscall disposeBuffers() = 0;
    virtual ASIOError __thiscall controlPanel() = 0;
    virtual ASIOError __thiscall future(long selector, void *opt) = 0;
    virtual ASIOError __thiscall outputReady() = 0;
};
