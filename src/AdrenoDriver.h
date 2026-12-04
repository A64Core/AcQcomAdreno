/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef AC_QCOM_ADRENO_DRIVER_H_
#define AC_QCOM_ADRENO_DRIVER_H_

#include "../include/AcAdrenoAbi.h"
#include "AdrenoRegs.h"

#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/graphics/IOAccelerator.h>

class AcQcomAdreno : public IOAccelerator {
OSDeclareDefaultStructors (AcQcomAdreno)

  public : virtual bool start (IOService *provider) override;
  virtual void     stop (IOService *provider) override;
  virtual void     free () override;
  virtual IOReturn newUserClient (task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                  IOUserClient **handler) override;
  virtual IOReturn callPlatformFunction (const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                         void *param3, void *param4) override;

  bool isHwReady () const
  {
    return mHwReady;
  }
  Adreno::GpuSmmu *smmu ()
  {
    return &mSmmu;
  }
  void     getDeviceInfo (AcAdrenoDeviceInfo *outInfo);
  IOReturn submitIndirectBuffer (uint64_t ibIova, uint32_t ibDwords, bool wait, uint64_t *outFence);
  IOReturn submitIndirectBuffers (const AcAdrenoIbEntry *entries, uint32_t count, bool wait, uint64_t *outFence);
  IOReturn submitBlit2D (const AcAdrenoBlit2DReq &req, uint64_t *outFence);
  IOReturn waitFence (uint64_t targetFence, uint32_t timeoutMs, uint64_t *outCompleted);
  void     recoverIfStuck (uint64_t targetFence, const char *reason);
  IOReturn blitMemoryDescriptors (IOMemoryDescriptor *srcDesc, IOMemoryDescriptor *dstDesc,
                                  AcAdrenoBlit2DReq *reqTemplate);

private:
  IOMemoryMap            *mGpuMap    = nullptr;
  volatile uint8_t       *mGpuBase   = nullptr;
  IOWorkLoop             *mWorkLoop  = nullptr;
  IOInterruptEventSource *mIrqSource = nullptr;
  IOLock                 *mRingLock  = nullptr;
  IOLock                 *mFenceLock = nullptr;

  Adreno::CmdDb   mCmdDb;
  Adreno::Gpucc   mGpucc;
  Adreno::GpuSmmu mSmmu;
  Adreno::Gmu     mGmu;

  IOBufferMemoryDescriptor *mSqeDesc     = nullptr;
  IOBufferMemoryDescriptor *mRingDesc    = nullptr;
  uint32_t                 *mRingVirt    = nullptr;
  uint32_t                  mRingWptr    = 0;
  IOBufferMemoryDescriptor *mShadowDesc  = nullptr;
  volatile uint32_t        *mShadowVirt  = nullptr;
  IOBufferMemoryDescriptor *mScratchDesc = nullptr;
  volatile uint32_t        *mScratchVirt = nullptr;

  uint32_t            mChipId            = 0x06090000u;
  volatile uint32_t   mIrqCount          = 0;
  volatile uint32_t   mLastIrqStatus     = 0;
  volatile bool       mCpErrorSeen       = false;
  uint32_t            mRecoveryFails     = 0;
  uint64_t            mNextFence         = 1ULL;
  volatile uint64_t   mCompletedFence    = 0ULL;
  bool                mHwReady           = false;
  bool                mZapLoaded         = false;
  bool                mTest2dPassed      = false;
  bool                mTest2dCopyPass    = false;
  bool                mRot90IsCcw        = false;
  bool                mGxAwake           = false;
  IOMemoryDescriptor *mCachedBlitDst     = nullptr;
  uint64_t            mCachedBlitDstIova = 0;
  uint64_t            mCachedBlitDstSize = 0;
  struct CachedBlitSrc {
    IOMemoryDescriptor *desc = nullptr;
    uint64_t            iova = 0;
    uint64_t            size = 0;
  };
  static constexpr uint32_t kBlitSrcCacheSlots = 16u;
  CachedBlitSrc             mCachedBlitSrc[kBlitSrcCacheSlots];
  uint32_t                  mCachedBlitSrcNext = 0;

  uint32_t gpuRd32 (uint32_t dwordOff) const
  {
    return *(volatile uint32_t *)(mGpuBase + (dwordOff << 2));
  }
  void gpuWr32 (uint32_t dwordOff, uint32_t val)
  {
    *(volatile uint32_t *)(mGpuBase + (dwordOff << 2)) = val;
  }
  void gpuWr64 (uint32_t dwordOff, uint64_t val)
  {
    gpuWr32 (dwordOff, (uint32_t)(val & 0xFFFFFFFFULL));
    gpuWr32 (dwordOff + 1u, (uint32_t)(val >> 32));
  }

  void     enableGccGpuClocks ();
  bool     allocAndMapGpuBuffers (const uint8_t *sqeFw, uint32_t sqeLen);
  bool     ensureRingSpaceLocked (uint32_t neededDwords);
  void     emitRing (uint32_t dword);
  void     emitBlit2DLocked (const AcAdrenoBlit2DReq &req, uint32_t tileW = 64u, uint32_t tileH = 512u);
  uint32_t calcBlit2DDwords (const AcAdrenoBlit2DReq &req, uint32_t tileW = 64u, uint32_t tileH = 512u) const;
  void     kickRingLocked ();
  bool     flushAndWaitIdle (uint32_t timeoutMs);
  bool     hwInit (const uint8_t *zapFw, uint32_t zapLen, uint64_t pilPhys, uint64_t pilSize);
  bool     programGpuRegistersAndStartSqe ();
  bool     recoverFromFaultLocked ();
  bool     runSelfTest ();
  bool     run2DSelfTest ();
  void     updateCompletedFence ();
  void     handleGpuInterrupt ();
  void     cleanupResources ();

  static void irqTrampoline (OSObject *owner, IOInterruptEventSource *sender, int count);
};

class IOAccelQcomAdrenoUserClient : public IOUserClient {
OSDeclareDefaultStructors (IOAccelQcomAdrenoUserClient)

  public : virtual bool initWithTask (task_t owningTask, void *securityToken, UInt32 type,
                                      OSDictionary *properties) override;
  virtual bool     start (IOService *provider) override;
  virtual IOReturn clientClose () override;
  virtual void     stop (IOService *provider) override;
  virtual void     free () override;
  virtual IOReturn externalMethod (uint32_t selector, IOExternalMethodArguments *args,
                                   IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

private:
  static constexpr uint32_t kMaxClientBuffers = 4096u;

  struct ClientBuffer {
    bool                inUse       = false;
    uint32_t            handle      = 0;
    IOMemoryDescriptor *desc        = nullptr;
    OSObject           *surfaceRef  = nullptr;
    IOMemoryMap        *userMap     = nullptr;
    uint64_t            gpuIova     = 0;
    uint64_t            size        = 0;
    uint64_t            cpuAddr     = 0;
    bool                cached      = true;
    bool                ownsPrepare = false;
  };

  AcQcomAdreno *mProvider   = nullptr;
  task_t        mOwningTask = nullptr;
  IOLock       *mLock       = nullptr;
  ClientBuffer *mBuffers    = nullptr;
  uint32_t      mNextHandle = 1u;

  IOReturn methodGetInfo (IOExternalMethodArguments *args);
  IOReturn methodAllocBuffer (IOExternalMethodArguments *args);
  IOReturn methodFreeBuffer (IOExternalMethodArguments *args);
  IOReturn methodMapIOSurface (IOExternalMethodArguments *args);
  IOReturn methodSubmitIB (IOExternalMethodArguments *args);
  IOReturn methodSubmitIBs (IOExternalMethodArguments *args);
  IOReturn methodWaitFence (IOExternalMethodArguments *args);
  IOReturn methodBlit2D (IOExternalMethodArguments *args);
  IOReturn methodFlushCache (IOExternalMethodArguments *args);
  IOReturn methodLog (IOExternalMethodArguments *args);
  bool     validateIovaRangeLocked (uint64_t iova, uint64_t bytes) const;
  void     releaseBufferSlotLocked (ClientBuffer &buf);
  void     releaseAllBuffers ();
};

#endif // AC_QCOM_ADRENO_DRIVER_H_
