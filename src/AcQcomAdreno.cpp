/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * Based on Linux drivers/gpu/drm/msm/adreno/a6xx_gpu.c and adreno_gpu.c:
 *   Copyright (c) 2017-2021, The Linux Foundation. All rights reserved.
 *   Copyright (c) 2022, Qualcomm Innovation Center, Inc. All rights reserved.
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "AdrenoDriver.h"

#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <string.h>

namespace {

// GPU virtual address layout (in GPU SMMU CB0)
static constexpr uint64_t kGpuSqeIova          = 0x01000000ULL;
static constexpr uint64_t kGpuRingIova         = 0x01020000ULL;
static constexpr uint32_t kGpuRingBytes        = 32768u;
static constexpr uint32_t kGpuRingDwords       = kGpuRingBytes >> 2;
static constexpr uint32_t kRingReserveDwords   = 64u;
static constexpr uint32_t kMaxBlitSubmitDwords = 64u;
static constexpr uint64_t kGpuShadowIova       = 0x01030000ULL;
static constexpr uint64_t kGpuScratchIova      = 0x01040000ULL;
static constexpr uint64_t kGpuTest2dIova       = 0x01050000ULL;
static constexpr uint64_t kGpuTest2dDstIova    = 0x01060000ULL;

// Ringbuffer control: BUFSZ = log2(32768 / 8) = 12, BLKSZ = log2(32 / 8) = 2.
static constexpr uint32_t kGpuRbCntlDefault = (2u << 8) | 12u;
static constexpr uint64_t kUcheTrapBase     = 0x0001FFFFFFFFF000ULL;
static constexpr uint32_t kA690GmemBytes    = 0x00400000u; // 4 MiB on-chip GMEM

static constexpr uint32_t kSelfTestMagic0 = 0xA690CAFEu;
static constexpr uint32_t kSelfTestMagic1 = 0x12345678u;
static constexpr uint32_t kSelfTestFence  = 0x00000001u;

static bool
ReadPropU64 (IOService *provider, const char *name, uint64_t *outVal)
{
  OSObject *obj = provider->getProperty (name);
  if (obj == nullptr) {
    return false;
  }
  if (OSData *data = OSDynamicCast (OSData, obj)) {
    if (data->getLength () >= sizeof (uint64_t)) {
      memcpy (outVal, data->getBytesNoCopy (), sizeof (uint64_t));
      return true;
    }
    if (data->getLength () >= sizeof (uint32_t)) {
      uint32_t v = 0;
      memcpy (&v, data->getBytesNoCopy (), sizeof (uint32_t));
      *outVal = v;
      return true;
    }
  } else if (OSNumber *num = OSDynamicCast (OSNumber, obj)) {
    *outVal = num->unsigned64BitValue ();
    return true;
  }
  return false;
}

static bool
ReadPropRegPair (IOService *provider, const char *name, uint64_t *outBase, uint64_t *outSize)
{
  OSData *data = OSDynamicCast (OSData, provider->getProperty (name));
  if ((data == nullptr) || (data->getLength () < (2u * sizeof (uint64_t)))) {
    return false;
  }
  const uint64_t *vals = reinterpret_cast<const uint64_t *> (data->getBytesNoCopy ());
  *outBase             = vals[0];
  *outSize             = vals[1];
  return true;
}

} // namespace

OSDefineMetaClassAndStructors (AcQcomAdreno, IOAccelerator)

  void AcQcomAdreno::irqTrampoline (OSObject *owner, IOInterruptEventSource *sender, int count)
{
  (void)sender;
  (void)count;
  if (AcQcomAdreno *self = OSDynamicCast (AcQcomAdreno, owner)) {
    self->handleGpuInterrupt ();
  }
}

void
AcQcomAdreno::updateCompletedFence ()
{
  if (mScratchVirt == nullptr) {
    return;
  }
  Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)(mScratchVirt + 4), 16u);
  uint32_t hwFence = mScratchVirt[4];

  if (mFenceLock != nullptr) {
    IOLockLock (mFenceLock);
    uint64_t cur   = mCompletedFence;
    uint32_t delta = hwFence - (uint32_t)(cur & 0xFFFFFFFFULL);
    if ((delta > 0u) && (delta < 0x80000000u)) {
      mCompletedFence = cur + delta;
      IOLockWakeup (mFenceLock, const_cast<uint64_t *> (&mCompletedFence), false);
    }
    IOLockUnlock (mFenceLock);
  }
}

void
AcQcomAdreno::handleGpuInterrupt ()
{
  if (mGpuBase == nullptr) {
    return;
  }
  uint32_t status = gpuRd32 (Adreno::kRegRbbmInt0Status);
  gpuWr32 (Adreno::kRegRbbmIntClearCmd, status);

  if ((status & (Adreno::kRbbmIntCpHwError | Adreno::kRbbmIntHangDetect)) != 0u) {
    // Mask error interrupts to prevent level-triggered IRQ storm while CP is halted.
    gpuWr32 (Adreno::kRegRbbmInt0Mask, Adreno::kRbbmIntCpCacheFlushTs);
    mCpErrorSeen     = true;
    uint32_t cpInt   = gpuRd32 (Adreno::kRegCpInterruptStatus);
    uint32_t cpFault = gpuRd32 (Adreno::kRegCpHwFault);
    uint32_t protSts = gpuRd32 (Adreno::kRegCpProtectStatus);
    uint32_t rptr    = gpuRd32 (Adreno::kRegCpRbRptr);
    uint32_t rbbmSts = gpuRd32 (Adreno::kRegRbbmStatus);
    gpuWr32 (Adreno::kRegCpSqeStatAddr, 1u);
    uint32_t sqeStat = gpuRd32 (Adreno::kRegCpSqeStatData);
    IOLog ("AcQcomAdreno: GPU error IRQ int0=0x%08x cpInt=0x%08x sqeOp=0x%08x prot=0x%08x fault=0x%08x rptr=%u wptr=%u "
           "rbbm=0x%08x\n",
           status, cpInt, sqeStat, protSts, cpFault, rptr, mRingWptr, rbbmSts);
    if (mRingVirt != nullptr) {
      uint32_t base = (rptr - 4u) & (kGpuRingDwords - 1u);
      IOLog ("AcQcomAdreno: ring[%u..+7]=%08x %08x %08x %08x | %08x %08x %08x %08x\n", base,
             mRingVirt[(base + 0u) & (kGpuRingDwords - 1u)], mRingVirt[(base + 1u) & (kGpuRingDwords - 1u)],
             mRingVirt[(base + 2u) & (kGpuRingDwords - 1u)], mRingVirt[(base + 3u) & (kGpuRingDwords - 1u)],
             mRingVirt[(base + 4u) & (kGpuRingDwords - 1u)], mRingVirt[(base + 5u) & (kGpuRingDwords - 1u)],
             mRingVirt[(base + 6u) & (kGpuRingDwords - 1u)], mRingVirt[(base + 7u) & (kGpuRingDwords - 1u)]);
    }
    if (mFenceLock != nullptr) {
      IOLockLock (mFenceLock);
      IOLockWakeup (mFenceLock, const_cast<uint64_t *> (&mCompletedFence), false);
      IOLockUnlock (mFenceLock);
    }
  }
  __asm__ volatile ("dsb sy" ::: "memory");

  mLastIrqStatus = status;
  OSIncrementAtomic (reinterpret_cast<volatile SInt32 *> (&mIrqCount));
  updateCompletedFence ();
}

void
AcQcomAdreno::enableGccGpuClocks ()
{
  OSDictionary *matching = IOService::serviceMatching ("AcQcomGcc");
  if (matching == nullptr) {
    return;
  }

  IOService *gcc = IOService::waitForMatchingService (matching, 5000000000ULL);
  matching->release ();
  if (gcc == nullptr) {
    IOLog ("AcQcomAdreno: timed out waiting for AcQcomGcc\n");
    return;
  }

  IOReturn kr = gcc->callPlatformFunction ("AcGccEnableGpu", true, nullptr, nullptr, nullptr, nullptr);
  gcc->release ();
  IOLog ("AcQcomAdreno: AcGccEnableGpu() -> 0x%x\n", kr);
}

bool
AcQcomAdreno::allocAndMapGpuBuffers (const uint8_t *sqeFw, uint32_t sqeLen)
{
  // Linux adreno_fw_create_bo() skips the 4-byte leading header of a660_sqe.fw;
  // SQE instruction stream begins at byte offset 4.
  if ((sqeFw == nullptr) || (sqeLen <= 8u)) {
    IOLog ("AcQcomAdreno: invalid SQE firmware length %u\n", sqeLen);
    return false;
  }
  const uint8_t *sqeCode    = sqeFw + 4u;
  uint32_t       sqeCodeLen = sqeLen - 4u;
  uint32_t       sqeVer     = 0;
  memcpy (&sqeVer, sqeCode, sizeof (sqeVer));
  IOLog ("AcQcomAdreno: loading SQE ucode len=%u firstWord=0x%08x (ver=0x%03x)\n", sqeCodeLen, sqeVer, sqeVer & 0xFFFu);

  uint64_t sqeAlloc = ((uint64_t)sqeCodeLen + 0xFFFULL) & ~0xFFFULL;
  mSqeDesc          = IOBufferMemoryDescriptor::inTaskWithOptions (kernel_task, kIODirectionInOut, sqeAlloc, 4096u);
  mRingDesc    = IOBufferMemoryDescriptor::inTaskWithOptions (kernel_task, kIODirectionInOut, kGpuRingBytes, 4096u);
  mShadowDesc  = IOBufferMemoryDescriptor::inTaskWithOptions (kernel_task, kIODirectionInOut, 4096u, 4096u);
  mScratchDesc = IOBufferMemoryDescriptor::inTaskWithOptions (kernel_task, kIODirectionInOut, 4096u, 4096u);

  if ((mSqeDesc == nullptr) || (mRingDesc == nullptr) || (mShadowDesc == nullptr) || (mScratchDesc == nullptr) ||
      (mSqeDesc->prepare () != kIOReturnSuccess) || (mRingDesc->prepare () != kIOReturnSuccess) ||
      (mShadowDesc->prepare () != kIOReturnSuccess) || (mScratchDesc->prepare () != kIOReturnSuccess)) {
    IOLog ("AcQcomAdreno: failed to allocate or prepare GPU buffers\n");
    return false;
  }

  uint8_t *sqeVa = reinterpret_cast<uint8_t *> (mSqeDesc->getBytesNoCopy ());
  mRingVirt      = reinterpret_cast<uint32_t *> (mRingDesc->getBytesNoCopy ());
  mShadowVirt    = reinterpret_cast<volatile uint32_t *> (mShadowDesc->getBytesNoCopy ());
  mScratchVirt   = reinterpret_cast<volatile uint32_t *> (mScratchDesc->getBytesNoCopy ());

  memset (sqeVa, 0, sqeAlloc);
  memcpy (sqeVa, sqeCode, sqeCodeLen);
  memset (mRingVirt, 0, kGpuRingBytes);
  memset (const_cast<uint32_t *> (mShadowVirt), 0, 4096u);
  memset (const_cast<uint32_t *> (mScratchVirt), 0, 4096u);

  Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)sqeVa, sqeAlloc);
  Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)mRingVirt, kGpuRingBytes);
  Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)mShadowVirt, 4096u);
  Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)mScratchVirt, 4096u);

  // GPU CB0 accesses SQE via unprivileged data reads (PNU=0, IND=0, matching Linux adreno_fw_create_bo)
  // while AP=0b01 (privileged=false) allows both PNU=0 and PNU=1 data reads/writes on GPU CB0.
  if (!mSmmu.mapGpuBuffer (mSqeDesc, kGpuSqeIova, sqeAlloc, false, false) ||
      !mSmmu.mapGpuBuffer (mRingDesc, kGpuRingIova, kGpuRingBytes, false, false) ||
      !mSmmu.mapGpuBuffer (mShadowDesc, kGpuShadowIova, 4096u, false, false) ||
      !mSmmu.mapGpuBuffer (mScratchDesc, kGpuScratchIova, 4096u, false, false)) {
    IOLog ("AcQcomAdreno: failed to map GPU buffers in gpu_smmu\n");
    return false;
  }

  mRingWptr = 0;
  return true;
}

bool
AcQcomAdreno::ensureRingSpaceLocked (uint32_t neededDwords)
{
  if (mCpErrorSeen || (neededDwords == 0u) || (neededDwords >= (kGpuRingDwords - kRingReserveDwords))) {
    return false;
  }

  uint32_t tailRoom    = kGpuRingDwords - mRingWptr;
  bool     needWrapPad = (tailRoom < neededDwords);
  uint32_t totalNeeded = neededDwords + (needWrapPad ? tailRoom : 0u);

  uint64_t deadlineAbs = 0;
  clock_interval_to_deadline (2000u, kMillisecondScale, &deadlineAbs);

  for (;;) {
    if (mCpErrorSeen) {
      return false;
    }
    uint32_t rptr       = gpuRd32 (Adreno::kRegCpRbRptr) & (kGpuRingDwords - 1u);
    uint32_t used       = (mRingWptr - rptr) & (kGpuRingDwords - 1u);
    uint32_t freeDwords = (kGpuRingDwords - 1u) - used;
    if (freeDwords >= (totalNeeded + kRingReserveDwords)) {
      break;
    }

    uint64_t nowAbs = 0;
    clock_get_uptime (&nowAbs);
    if (nowAbs >= deadlineAbs) {
      IOLog ("AcQcomAdreno: ring space timeout rptr=%u wptr=%u need=%u rbbm=0x%08x\n", rptr, mRingWptr, totalNeeded,
             gpuRd32 (Adreno::kRegRbbmStatus));
      return false;
    }
    IOSleep (1u);
  }

  if (needWrapPad) {
    // Pad the remaining tail dwords with a single CP_NOP packet so no submission
    // splits a PM4 packet across the ringbuffer wrap boundary.
    emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpNop, (uint16_t)(tailRoom - 1u)));
    for (uint32_t i = 1u; i < tailRoom; i++) {
      emitRing (0u);
    }
  }
  return true;
}

void
AcQcomAdreno::emitRing (uint32_t dword)
{
  mRingVirt[mRingWptr] = dword;
  mRingWptr            = (mRingWptr + 1u) & (kGpuRingDwords - 1u);
}

void
AcQcomAdreno::kickRingLocked ()
{
  Adreno::CleanVa ((uint64_t)(uintptr_t)mRingVirt, kGpuRingBytes);
  __asm__ volatile ("dsb sy" ::: "memory");

  // Fenced write to CP_RB_WPTR.
  gpuWr32 (Adreno::kRegCpRbWptr, mRingWptr);
  __asm__ volatile ("dsb sy" ::: "memory");
  for (uint32_t f = 0; f < 100u; f++) {
    if ((mGmu.rd32 (Adreno::kRegGmuAhbFenceStatus) & 1u) == 0u) {
      break;
    }
    IODelay (10);
    gpuWr32 (Adreno::kRegCpRbWptr, mRingWptr);
    __asm__ volatile ("dsb sy" ::: "memory");
  }
}

bool
AcQcomAdreno::flushAndWaitIdle (uint32_t timeoutMs)
{
  mCpErrorSeen = false;
  kickRingLocked ();

  for (uint32_t i = 0; i < (timeoutMs * 10u); i++) {
    uint32_t int0 = gpuRd32 (Adreno::kRegRbbmInt0Status);
    if (mCpErrorSeen || ((int0 & (Adreno::kRbbmIntCpHwError | Adreno::kRbbmIntHangDetect)) != 0u)) {
      break;
    }
    uint32_t rptr   = gpuRd32 (Adreno::kRegCpRbRptr);
    uint32_t status = gpuRd32 (Adreno::kRegRbbmStatus);
    if ((rptr == mRingWptr) && ((status & ~Adreno::kRbbmStatusCpAhbBusyCxMaster) == 0u)) {
      return !mCpErrorSeen;
    }
    IODelay (100);
  }

  gpuWr32 (Adreno::kRegCpSqeStatAddr, 1u);
  uint32_t sqeStat = gpuRd32 (Adreno::kRegCpSqeStatData);
  IOLog ("AcQcomAdreno: GPU idle %s rptr=%u wptr=%u rbbmStatus=0x%08x int0=0x%08x cpInt=0x%08x sqeOp=0x%08x "
         "prot=0x%08x cpFault=0x%08x\n",
         mCpErrorSeen ? "CP_ERROR" : "timeout", gpuRd32 (Adreno::kRegCpRbRptr), mRingWptr,
         gpuRd32 (Adreno::kRegRbbmStatus), gpuRd32 (Adreno::kRegRbbmInt0Status),
         gpuRd32 (Adreno::kRegCpInterruptStatus), sqeStat, gpuRd32 (Adreno::kRegCpProtectStatus),
         gpuRd32 (Adreno::kRegCpHwFault));
  mSmmu.dumpFaults ("idle_timeout");
  mGmu.dumpState ("idle_timeout");
  return false;
}

uint32_t
AcQcomAdreno::calcBlit2DDwords (const AcAdrenoBlit2DReq &req, uint32_t tileW, uint32_t tileH) const
{
  const bool     isFill = (req.op == kAcAdrenoBlitOpFill);
  const uint32_t rotate = (req.flags & kAcAdrenoBlitRotateMask) >> kAcAdrenoBlitRotateShift;
  if (!isFill && ((rotate == 1u) || (rotate == 3u)) && (tileW > 0u) && (tileH > 0u) &&
      ((req.width > tileW) || (req.height > tileH))) {
    uint32_t nx    = (req.width + tileW - 1u) / tileW;
    uint32_t ny    = (req.height + tileH - 1u) / tileH;
    uint32_t tiles = nx * ny;
    uint32_t total = 48u + (tiles * 10u);
    if (total <= (kGpuRingDwords / 2u)) {
      return total;
    }
  }
  return kMaxBlitSubmitDwords;
}

void
AcQcomAdreno::emitBlit2DLocked (const AcAdrenoBlit2DReq &req, uint32_t tileW, uint32_t tileH)
{
  const bool     isFill   = (req.op == kAcAdrenoBlitOpFill);
  const uint32_t rotate   = (req.flags & kAcAdrenoBlitRotateMask) >> kAcAdrenoBlitRotateShift;
  const uint32_t hwRotate = (mRot90IsCcw && ((rotate == 1u) || (rotate == 3u))) ? (4u - rotate) : rotate;
  const uint32_t bltCntl =
    (hwRotate & 7u) | (isFill ? (1u << 7) : 0u) | (Adreno::kA6xxFmt8888Unorm << 8) | (0xFu << 20);
  const uint32_t dstInfo = Adreno::kA6xxFmt8888Unorm | ((req.dstSwap & 3u) << 10);
  const uint32_t outInfo = (Adreno::kA6xxFmt8888Unorm << 3) | (0xFu << 12);
  // PIXEL_OP_BLENDING(1) with premultiplied SRC_OVER: ONE(1) / ONE_MINUS_SRC_ALPHA(7).
  const uint32_t pixCntl =
    ((req.flags & kAcAdrenoBlitBlendOver) != 0u) ? (1u | (1u << 6) | (7u << 14) | (1u << 19) | (7u << 27)) : 0u;

  // Enter A6xx 2D blit mode and configure full CCU cache (color cache at GMEM +1 MiB, depth at 0).
  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpSetMarker, 1u));
  emitRing (Adreno::kPm4MarkerBlit2DScale);

  emitRing (Adreno::Pm4Pkt4 (Adreno::kRegRbCcuCntl, 1u));
  emitRing ((1u << 0) | (1u << 2) | (2u << 10) | (0x100u << 23));

  // Program static RB/GRAS/SP A2D pipeline state and destination surface once.
  emitRing (Adreno::Pm4Pkt4 (Adreno::kRegRbA2dBltCntl, 2u));
  emitRing (bltCntl);
  emitRing (pixCntl);

  emitRing (Adreno::Pm4Pkt4 (Adreno::kRegGrasA2dBltCntl, 1u));
  emitRing (bltCntl);

  emitRing (Adreno::Pm4Pkt4 (Adreno::kRegSpA2dOutputInfo, 1u));
  emitRing (outInfo);

  emitRing (Adreno::Pm4Pkt4 (Adreno::kRegRbA2dDestBufInfo, 4u));
  emitRing (dstInfo);
  emitRing ((uint32_t)(req.dstIova & 0xFFFFFFFFULL));
  emitRing ((uint32_t)(req.dstIova >> 32));
  emitRing ((req.dstPitch >> 6) & 0xFFFFu);

  if (isFill) {
    const uint32_t destTl = ((req.dstY & 0x3FFFu) << 16) | (req.dstX & 0x3FFFu);
    const uint32_t destBr = (((req.dstY + req.height - 1u) & 0x3FFFu) << 16) | ((req.dstX + req.width - 1u) & 0x3FFFu);
    emitRing (Adreno::Pm4Pkt4 (Adreno::kRegGrasA2dDestTl, 2u));
    emitRing (destTl);
    emitRing (destBr);

    emitRing (Adreno::Pm4Pkt4 (Adreno::kRegGrasA2dSrcXmin, 4u));
    emitRing (0u);
    emitRing (0u);
    emitRing (0u);
    emitRing (0u);

    emitRing (Adreno::Pm4Pkt4 (Adreno::kRegTpl1A2dSrcTexInfo, 5u));
    emitRing (0u);
    emitRing (0u);
    emitRing (0u);
    emitRing (0u);
    emitRing (0u);

    emitRing (Adreno::Pm4Pkt4 (Adreno::kRegRbA2dClearColorDw0, 4u));
    emitRing (req.colorRgba[0] & 0xFFu);
    emitRing (req.colorRgba[1] & 0xFFu);
    emitRing (req.colorRgba[2] & 0xFFu);
    emitRing (req.colorRgba[3] & 0xFFu);

    emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpBlit, 1u));
    emitRing (Adreno::kPm4BlitOpScale);
  } else {
    uint32_t srcInfo = Adreno::kA6xxFmt8888Unorm | ((req.srcSwap & 3u) << 10);
    uint32_t srcSize = (((req.srcHeight - 1u) & 0x7FFFu) << 15) | ((req.srcWidth - 1u) & 0x7FFFu);
    emitRing (Adreno::Pm4Pkt4 (Adreno::kRegTpl1A2dSrcTexInfo, 5u));
    emitRing (srcInfo);
    emitRing (srcSize);
    emitRing ((uint32_t)(req.srcIova & 0xFFFFFFFFULL));
    emitRing ((uint32_t)(req.srcIova >> 32));
    emitRing (((req.srcPitch >> 6) & 0x7FFFu) << 9);

    // For 90/270-degree linear-to-linear rotation, split destination into cache-friendly tiles
    // (64 px wide x 512 px tall -> 128 KiB source working set fits completely in A690 UCHE L2,
    // avoiding 16x cache-line thrashing from column-strided DRAM reads).
    bool useTiled = ((rotate == 1u) || (rotate == 3u)) && (tileW > 0u) && (tileH > 0u) &&
                    ((req.width > tileW) || (req.height > tileH));
    if (useTiled) {
      uint32_t nx = (req.width + tileW - 1u) / tileW;
      uint32_t ny = (req.height + tileH - 1u) / tileH;
      if ((48u + (nx * ny * 10u)) > (kGpuRingDwords / 2u)) {
        useTiled = false;
      }
    }

    if (useTiled) {
      for (uint32_t tx = 0u; tx < req.width; tx += tileW) {
        uint32_t tw = ((tx + tileW) <= req.width) ? tileW : (req.width - tx);
        for (uint32_t ty = 0u; ty < req.height; ty += tileH) {
          uint32_t th = ((ty + tileH) <= req.height) ? tileH : (req.height - ty);

          uint32_t dx0 = req.dstX + tx;
          uint32_t dy0 = req.dstY + ty;
          uint32_t dx1 = dx0 + tw - 1u;
          uint32_t dy1 = dy0 + th - 1u;

          uint32_t sx0, sx1, sy0, sy1;
          if (rotate == 1u) {
            // 90 CW: dst_x = (W - 1) - src_y, dst_y = src_x
            sx0 = req.srcX + ty;
            sx1 = sx0 + th;
            sy0 = req.srcY + (req.width - tx - tw);
            sy1 = sy0 + tw;
          } else {
            // 270 CW (90 CCW): dst_x = src_y, dst_y = (H - 1) - src_x
            sx0 = req.srcX + (req.height - ty - th);
            sx1 = sx0 + th;
            sy0 = req.srcY + tx;
            sy1 = sy0 + tw;
          }

          emitRing (Adreno::Pm4Pkt4 (Adreno::kRegGrasA2dDestTl, 2u));
          emitRing (((dy0 & 0x3FFFu) << 16) | (dx0 & 0x3FFFu));
          emitRing (((dy1 & 0x3FFFu) << 16) | (dx1 & 0x3FFFu));

          emitRing (Adreno::Pm4Pkt4 (Adreno::kRegGrasA2dSrcXmin, 4u));
          emitRing ((sx0 & 0x1FFFFu) << 8);
          emitRing ((sx1 & 0x1FFFFu) << 8);
          emitRing ((sy0 & 0x1FFFFu) << 8);
          emitRing ((sy1 & 0x1FFFFu) << 8);

          emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpBlit, 1u));
          emitRing (Adreno::kPm4BlitOpScale);
        }
      }
    } else {
      const uint32_t destTl = ((req.dstY & 0x3FFFu) << 16) | (req.dstX & 0x3FFFu);
      const uint32_t destBr =
        (((req.dstY + req.height - 1u) & 0x3FFFu) << 16) | ((req.dstX + req.width - 1u) & 0x3FFFu);
      const uint32_t srcRectW = ((rotate & 1u) != 0u) ? req.height : req.width;
      const uint32_t srcRectH = ((rotate & 1u) != 0u) ? req.width : req.height;

      emitRing (Adreno::Pm4Pkt4 (Adreno::kRegGrasA2dDestTl, 2u));
      emitRing (destTl);
      emitRing (destBr);

      emitRing (Adreno::Pm4Pkt4 (Adreno::kRegGrasA2dSrcXmin, 4u));
      emitRing ((req.srcX & 0x1FFFFu) << 8);
      emitRing (((req.srcX + srcRectW) & 0x1FFFFu) << 8);
      emitRing ((req.srcY & 0x1FFFFu) << 8);
      emitRing (((req.srcY + srcRectH) & 0x1FFFFu) << 8);

      emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpBlit, 1u));
      emitRing (Adreno::kPm4BlitOpScale);
    }
  }

  // Wait for all 2D blit ops and flush CCU color cache to DRAM.
  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpWaitForIdle, 0u));

  uint64_t ccuFlushTsIova = kGpuScratchIova + 32ULL;
  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpEventWrite, 4u));
  emitRing (Adreno::kPm4EventCcuFlushColorTs);
  emitRing ((uint32_t)(ccuFlushTsIova & 0xFFFFFFFFULL));
  emitRing ((uint32_t)(ccuFlushTsIova >> 32));
  emitRing (0u);

  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpWaitForIdle, 0u));
}

bool
AcQcomAdreno::programGpuRegistersAndStartSqe ()
{
  // Clear GBIF halt.
  gpuWr32 (Adreno::kRegGbifHalt, 0u);
  (void)gpuRd32 (Adreno::kRegGbifHalt);
  gpuWr32 (Adreno::kRegRbbmGbifHalt, 0u);
  (void)gpuRd32 (Adreno::kRegRbbmGbifHalt);

  uint32_t rbbmStatus = gpuRd32 (Adreno::kRegRbbmStatus);
  if (rbbmStatus == 0xFFFFFFFFu) {
    IOLog ("AcQcomAdreno: GPU MMIO returned 0xFFFFFFFF\n");
    return false;
  }

  // Disable secure trusted range.
  gpuWr32 (Adreno::kRegRbbmSecvidTsbCntl, 0u);
  gpuWr64 (Adreno::kRegRbbmSecvidTsbTrustBase, 0ULL);
  gpuWr32 (Adreno::kRegRbbmSecvidTsbTrustSize, 0u);

  // Enable 64-bit addressing across all GPU blocks.
  gpuWr32 (Adreno::kRegCpAddrModeCntl, 1u);
  gpuWr32 (Adreno::kRegVscAddrModeCntl, 1u);
  gpuWr32 (Adreno::kRegGrasAddrModeCntl, 1u);
  gpuWr32 (Adreno::kRegRbAddrModeCntl, 1u);
  gpuWr32 (Adreno::kRegPcAddrModeCntl, 1u);
  gpuWr32 (Adreno::kRegHlsqAddrModeCntl, 1u);
  gpuWr32 (Adreno::kRegVfdAddrModeCntl, 1u);
  gpuWr32 (Adreno::kRegVpcAddrModeCntl, 1u);
  gpuWr32 (Adreno::kRegUcheAddrModeCntl, 1u);
  gpuWr32 (Adreno::kRegSpAddrModeCntl, 1u);
  gpuWr32 (Adreno::kRegTpl1AddrModeCntl, 1u);
  gpuWr32 (Adreno::kRegRbbmSecvidTsbAddrMode, 1u);

  // Program A690 HWCG (disable SP clock while updating).
  mGmu.wr32 (Adreno::kRegGmuAoCgcModeCntl, 0x00020200u);
  mGmu.wr32 (Adreno::kRegGmuAoCgcDelayCntl, 0x00010111u);
  mGmu.wr32 (Adreno::kRegGmuAoCgcHystCntl, 0x00005555u);
  mGmu.rmw32 (Adreno::kRegGmuGxSptpracClkCtrl, 1u, 0u);
  for (uint32_t i = 0; i < (sizeof (Adreno::kA690Hwcg) / sizeof (Adreno::kA690Hwcg[0])); i++) {
    gpuWr32 (Adreno::kA690Hwcg[i].offset, Adreno::kA690Hwcg[i].value);
  }
  mGmu.rmw32 (Adreno::kRegGmuGxSptpracClkCtrl, 0u, 1u);
  gpuWr32 (Adreno::kRegRbbmClockCntl, 0x8AA8AA82u);

  // QoS, busy counters, UCHE, ROQ, LPAC, mem pool, PC ECO, AHB, UBWC 4.0 HBB=16.
  gpuWr32 (Adreno::kRegRbbmGbifClientQosCntl, 0x3u);
  gpuWr32 (Adreno::kRegRbbmPerfctrGpuBusyMask, 0xFFFFFFFFu);
  gpuWr64 (Adreno::kRegUcheWriteRangeMax, kUcheTrapBase + 0xFC0ULL);
  gpuWr64 (Adreno::kRegUcheTrapBase, kUcheTrapBase);
  gpuWr64 (Adreno::kRegUcheWriteThruBase, kUcheTrapBase);
  gpuWr64 (Adreno::kRegUcheGmemRangeMin, 0x00100000ULL);
  gpuWr64 (Adreno::kRegUcheGmemRangeMax, 0x00100000ULL + kA690GmemBytes - 1ULL);
  gpuWr32 (Adreno::kRegUcheFilterCntl, 0x804u);
  gpuWr32 (Adreno::kRegUcheCacheWays, 0x4u);

  gpuWr32 (Adreno::kRegCpRoqThresholds2, 0x02000140u);
  gpuWr32 (Adreno::kRegCpRoqThresholds1, 0x8040362Cu);
  gpuWr32 (Adreno::kRegCpLpacProgFifoSize, 0x00000020u);
  gpuWr32 (Adreno::kRegCpMemPoolSize, 128u);
  gpuWr32 (Adreno::kRegPcDbgEcoCntl, 0x00800200u);
  gpuWr32 (Adreno::kRegCpAhbCntl, 1u);
  gpuWr32 (Adreno::kRegRbbmPerfctrCntl, 1u);
  gpuWr32 (Adreno::kRegCpPerfctrCpSel0, 0u); // PERF_CP_ALWAYS_COUNT

  // UBWC 4.0 HBB=16 config.
  gpuWr32 (Adreno::kRegRbNcModeCntl, 0x00000806u);
  gpuWr32 (Adreno::kRegTpl1NcModeCntl, 0x00000006u);
  gpuWr32 (Adreno::kRegSpNcModeCntl, 0x00000026u);
  gpuWr32 (Adreno::kRegUcheModeCntl, 0x00600000u);
  gpuWr32 (Adreno::kRegRbbmNcModeCntl, 1u);

  // Hang detection & UCHE PF & bicubic weights.
  gpuWr32 (Adreno::kRegRbbmInterfaceHangIntCtl, (1u << 30) | 0x4FFFFFu);
  gpuWr32 (Adreno::kRegUcheClientPf, (1u << 7) | 1u);
  gpuWr32 (Adreno::kRegTpl1BicubicWeightsBase + 0u, 0x00000000u);
  gpuWr32 (Adreno::kRegTpl1BicubicWeightsBase + 1u, 0x3FE05FF4u);
  gpuWr32 (Adreno::kRegTpl1BicubicWeightsBase + 2u, 0x3FA0EBEEu);
  gpuWr32 (Adreno::kRegTpl1BicubicWeightsBase + 3u, 0x3F5193EDu);
  gpuWr32 (Adreno::kRegTpl1BicubicWeightsBase + 4u, 0x3F0243F0u);

  // GMU busy & power counters.
  mGmu.wr32 (Adreno::kRegGmuAoGpuCxBusyMask, 0xFF000000u);
  mGmu.rmw32 (Adreno::kRegGmuCxPwrCounterSel0, 0xFFu, (1u << 5));
  mGmu.wr32 (Adreno::kRegGmuCxPwrCounterEnable, 1u);

  // A690 CP_PROTECT (countMax = 48, last entry placed at slot 47).
  gpuWr32 (Adreno::kRegCpProtectCntl, (1u << 0) | (1u << 1) | (1u << 3));
  uint32_t protCount = (uint32_t)(sizeof (Adreno::kA690ProtectRegs) / sizeof (Adreno::kA690ProtectRegs[0]));
  for (uint32_t i = 0; i < (protCount - 1u); i++) {
    gpuWr32 (Adreno::kRegCpProtectBase + i, Adreno::kA690ProtectRegs[i]);
  }
  gpuWr32 (Adreno::kRegCpProtectBase + 47u, Adreno::kA690ProtectRegs[protCount - 1u]);

  // A690 specific chicken/UCHE/APRIV settings.
  gpuWr32 (Adreno::kRegCpChickenDbg, 0x00028801u);
  gpuWr32 (Adreno::kRegRbbmGbifClientQosCntl, 0u);
  gpuWr32 (Adreno::kRegUcheCmdqConfig, 0x90u);
  gpuWr32 (Adreno::kRegCpAprivCntl, (1u << 6) | (1u << 5) | (1u << 3) | (1u << 2) | (1u << 1));

  // Unmask GPU RBBM interrupts.
  gpuWr32 (Adreno::kRegRbbmIntClearCmd, 0xFFFFFFFFu);
  gpuWr32 (Adreno::kRegRbbmInt0Mask, Adreno::kA6xxIntMask);

  // Reset ring write pointer and shadow rptr.
  mRingWptr = 0u;
  memset (mRingVirt, 0, kGpuRingBytes);
  memset (const_cast<uint32_t *> (mShadowVirt), 0, 64u);
  Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)mRingVirt, kGpuRingBytes);
  Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)mShadowVirt, 64u);

  // Configure SQE and Ringbuffer 0.
  gpuWr64 (Adreno::kRegCpSqeInstrBase, kGpuSqeIova);
  gpuWr64 (Adreno::kRegCpRbBase, kGpuRingIova);
  gpuWr32 (Adreno::kRegCpRbCntl, kGpuRbCntlDefault);
  gpuWr64 (Adreno::kRegCpRbRptrAddr, kGpuShadowIova);
  gpuWr32 (Adreno::kRegCpRbWptr, 0u);
  __asm__ volatile ("dsb sy" ::: "memory");

  // Start SQE Command Processor.
  gpuWr32 (Adreno::kRegCpSqeCntl, 1u);
  __asm__ volatile ("dsb sy" ::: "memory");

  // Submit CP_ME_INIT.
  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpMeInit, 8u));
  emitRing (0x0000002Fu);
  emitRing (0x00000003u);
  emitRing (0x20000000u);
  emitRing (0x00000000u);
  emitRing (0x00000000u);
  emitRing (0x00000000u);
  emitRing (0x00000000u);
  emitRing (0x00000000u);

  if (!flushAndWaitIdle (200u)) {
    IOLog ("AcQcomAdreno: CP_ME_INIT failed\n");
    return false;
  }
  return true;
}

bool
AcQcomAdreno::recoverFromFaultLocked ()
{
  if (mRecoveryFails >= 3u) {
    return false;
  }
  IOLog ("AcQcomAdreno: initiating GPU soft-reset recovery #%u (cpErr=%d rbbm=0x%08x)\n", mRecoveryFails + 1u,
         mCpErrorSeen ? 1 : 0, gpuRd32 (Adreno::kRegRbbmStatus));

  // Mask interrupts during reset.
  gpuWr32 (Adreno::kRegRbbmInt0Mask, 0u);
  gpuWr32 (Adreno::kRegRbbmIntClearCmd, 0xFFFFFFFFu);

  // Halt GBIF cleanly before RBBM soft reset.
  gpuWr32 (Adreno::kRegRbbmGbifHalt, 1u);
  for (uint32_t i = 0; i < 100u; i++) {
    if ((gpuRd32 (Adreno::kRegRbbmGbifHaltAck) & 1u) != 0u) {
      break;
    }
    IODelay (50);
  }

  // Trigger RBBM soft reset and clear it.
  gpuWr32 (Adreno::kRegRbbmSwResetCmd, 1u);
  __asm__ volatile ("dsb sy" ::: "memory");
  IODelay (1000);
  gpuWr32 (Adreno::kRegRbbmSwResetCmd, 0u);
  __asm__ volatile ("dsb sy" ::: "memory");
  IODelay (1000);

  // Release GBIF halt (not cleared by RBBM_SW_RESET_CMD!) and clear any latched SMMU CB0 fault.
  gpuWr32 (Adreno::kRegRbbmGbifHalt, 0u);
  __asm__ volatile ("dsb sy" ::: "memory");
  IODelay (200);
  mSmmu.clearGpuFaults ();

  mCpErrorSeen = false;
  if (!programGpuRegistersAndStartSqe ()) {
    mRecoveryFails++;
    IOLog ("AcQcomAdreno: GPU soft-reset recovery FAILED (fails=%u)\n", mRecoveryFails);
    mCpErrorSeen = true;
    return false;
  }
  mRecoveryFails = 0u;

  // Restore non-secure trust mode.
  gpuWr32 (Adreno::kRegRbbmSecvidTrustCntl, 0u);
  __asm__ volatile ("dsb sy" ::: "memory");

  // Advance completed fence to unblock any pending waiters cleanly.
  if (mFenceLock != nullptr) {
    IOLockLock (mFenceLock);
    uint64_t done   = (mNextFence > 0ULL) ? (mNextFence - 1ULL) : 0ULL;
    mCompletedFence = done;
    if (mScratchVirt != nullptr) {
      mScratchVirt[4] = static_cast<uint32_t> (done & 0xFFFFFFFFULL);
      Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)(mScratchVirt + 4), 16u);
    }
    IOLockWakeup (mFenceLock, const_cast<uint64_t *> (&mCompletedFence), false);
    IOLockUnlock (mFenceLock);
  }

  IOLog ("AcQcomAdreno: GPU soft-reset recovery COMPLETE (rptr=%u trustCntl=0x%08x)\n", gpuRd32 (Adreno::kRegCpRbRptr),
         gpuRd32 (Adreno::kRegRbbmSecvidTrustCntl));
  return true;
}

bool
AcQcomAdreno::hwInit (const uint8_t *zapFw, uint32_t zapLen, uint64_t pilPhys, uint64_t pilSize)
{
  if (!mGmu.setOobGpu ()) {
    return false;
  }
  mGxAwake = true;

  uint32_t rbbmStatus = gpuRd32 (Adreno::kRegRbbmStatus);
  IOLog ("AcQcomAdreno: GX awake (rbbmStatus=0x%08x, status3=0x%08x)\n", rbbmStatus, gpuRd32 (Adreno::kRegRbbmStatus3));
  if (rbbmStatus == 0xFFFFFFFFu) {
    IOLog ("AcQcomAdreno: GPU MMIO returned 0xFFFFFFFF after OOB_GPU_SET\n");
    mGmu.clearOobGpu ();
    mGxAwake = false;
    return false;
  }

  // Program TrustZone GPU SMMU aperture for CB0 (if SCM call is supported).
  Adreno::Scm::setGpuSmmuAperture ((uint32_t)mSmmu.gpuCbIndex ());

  if (!programGpuRegistersAndStartSqe ()) {
    mGmu.clearOobGpu ();
    mGxAwake = false;
    return false;
  }
  IOLog ("AcQcomAdreno: CP_ME_INIT complete (rptr=%u trustCntl=0x%08x)\n", gpuRd32 (Adreno::kRegCpRbRptr),
         gpuRd32 (Adreno::kRegRbbmSecvidTrustCntl));

  // Transition GPU out of secure mode:
  // - If zap-firmware is provided (EL1 under QHEE), authenticate via TrustZone PAS and issue CP_SET_SECURE_MODE(0).
  // - Otherwise (EL2 / slbounce where QHEE is absent), clear RBBM_SECVID_TRUST_CNTL directly, matching Linux a6xx_gpu.
  if ((zapFw != nullptr) && (zapLen > 0u) && (pilPhys != 0ULL)) {
    int zapRet = Adreno::Scm::loadZapShader (zapFw, zapLen, pilPhys, pilSize);
    if (zapRet == 0) {
      emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpSetSecureMode, 1u));
      emitRing (0x00000000u);
      if (!flushAndWaitIdle (200u)) {
        IOLog ("AcQcomAdreno: CP_SET_SECURE_MODE(0) failed\n");
        mGmu.clearOobGpu ();
        mGxAwake = false;
        return false;
      }
      uint32_t trustAfter = gpuRd32 (Adreno::kRegRbbmSecvidTrustCntl);
      mZapLoaded          = (trustAfter == 0u);
      IOLog ("AcQcomAdreno: Zap Shader active (trustCntl=0x%08x)\n", trustAfter);
    } else {
      IOLog ("AcQcomAdreno: Zap Shader SCM load returned %d (trustCntl=0x%08x); continuing\n", zapRet,
             gpuRd32 (Adreno::kRegRbbmSecvidTrustCntl));
    }
  } else {
    gpuWr32 (Adreno::kRegRbbmSecvidTrustCntl, 0u);
    __asm__ volatile ("dsb sy" ::: "memory");
    uint32_t trustAfter = gpuRd32 (Adreno::kRegRbbmSecvidTrustCntl);
    mZapLoaded          = (trustAfter == 0u);
    IOLog ("AcQcomAdreno: direct SECVID_TRUST_CNTL=0 (trustCntl=0x%08x)\n", trustAfter);
  }

  return true;
}

bool
AcQcomAdreno::run2DSelfTest ()
{
  IOBufferMemoryDescriptor *testDesc =
    IOBufferMemoryDescriptor::inTaskWithOptions (kernel_task, kIODirectionInOut, 4096u, 4096u);
  if ((testDesc == nullptr) || (testDesc->prepare () != kIOReturnSuccess)) {
    if (testDesc != nullptr) {
      testDesc->release ();
    }
    return false;
  }

  uint32_t *testVa = reinterpret_cast<uint32_t *> (testDesc->getBytesNoCopy ());
  memset (testVa, 0, 4096u);
  Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)testVa, 4096u);

  if (!mSmmu.mapGpuBuffer (testDesc, kGpuTest2dIova, 4096u, false, false)) {
    testDesc->complete ();
    testDesc->release ();
    return false;
  }

  AcAdrenoBlit2DReq req = {};
  req.op                = kAcAdrenoBlitOpFill;
  req.dstIova           = kGpuTest2dIova;
  req.dstPitch          = 64u;
  req.dstSwap           = kAcAdrenoSwapRgba;
  req.dstX              = 0u;
  req.dstY              = 0u;
  req.width             = 16u;
  req.height            = 16u;
  req.colorRgba[0]      = 0x12u;
  req.colorRgba[1]      = 0x34u;
  req.colorRgba[2]      = 0x56u;
  req.colorRgba[3]      = 0x78u;

  emitBlit2DLocked (req);

  uint64_t fenceIova = kGpuScratchIova + 16ULL;
  uint32_t fenceVal  = 2u;
  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpEventWrite, 4u));
  emitRing (Adreno::kPm4EventCacheFlushTs | Adreno::kPm4EventWriteIrq);
  emitRing ((uint32_t)(fenceIova & 0xFFFFFFFFULL));
  emitRing ((uint32_t)(fenceIova >> 32));
  emitRing (fenceVal);

  bool idleOk = flushAndWaitIdle (200u);
  Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)testVa, 4096u);

  uint32_t px0   = testVa[0];
  uint32_t px255 = testVa[255];
  bool     pass  = idleOk && (px0 == 0x78563412u) && (px255 == 0x78563412u);

  IOLog ("AcQcomAdreno: 2D ENGINE SELF-TEST %s (px0=0x%08x px255=0x%08x)\n", pass ? "PASSED" : "FAILED", px0, px255);

  if (pass) {
    IOBufferMemoryDescriptor *dstDesc =
      IOBufferMemoryDescriptor::inTaskWithOptions (kernel_task, kIODirectionInOut, 4096u, 4096u);
    if ((dstDesc != nullptr) && (dstDesc->prepare () == kIOReturnSuccess)) {
      uint32_t *dstVa = reinterpret_cast<uint32_t *> (dstDesc->getBytesNoCopy ());
      memset (dstVa, 0, 4096u);
      Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)dstVa, 4096u);

      if (mSmmu.mapGpuBuffer (dstDesc, kGpuTest2dDstIova, 4096u, false, false)) {
        AcAdrenoBlit2DReq copyReq = {};
        copyReq.op                = kAcAdrenoBlitOpCopy;
        copyReq.dstIova           = kGpuTest2dDstIova;
        copyReq.dstPitch          = 64u;
        copyReq.dstSwap           = kAcAdrenoSwapRgba;
        copyReq.dstX              = 0u;
        copyReq.dstY              = 0u;
        copyReq.width             = 16u;
        copyReq.height            = 16u;
        copyReq.srcIova           = kGpuTest2dIova;
        copyReq.srcPitch          = 64u;
        copyReq.srcWidth          = 16u;
        copyReq.srcHeight         = 16u;
        copyReq.srcSwap           = kAcAdrenoSwapRgba;

        emitBlit2DLocked (copyReq);

        emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpEventWrite, 4u));
        emitRing (Adreno::kPm4EventCacheFlushTs | Adreno::kPm4EventWriteIrq);
        emitRing ((uint32_t)(fenceIova & 0xFFFFFFFFULL));
        emitRing ((uint32_t)(fenceIova >> 32));
        emitRing (3u);

        bool copyIdle = flushAndWaitIdle (200u);
        Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)dstVa, 4096u);
        uint32_t c0     = dstVa[0];
        uint32_t c255   = dstVa[255];
        mTest2dCopyPass = copyIdle && (c0 == 0x78563412u) && (c255 == 0x78563412u);
        IOLog ("AcQcomAdreno: 2D COPY SELF-TEST %s (c0=0x%08x c255=0x%08x)\n", mTest2dCopyPass ? "PASSED" : "FAILED",
               c0, c255);

        // Calibrate A690 2D ROTATE_90 direction on live silicon: (0,0) -> (15,0) is CW, (0,15) is CCW.
        if (mTest2dCopyPass) {
          memset (testVa, 0, 4096u);
          memset (dstVa, 0, 4096u);
          testVa[0]  = 0xAABBCCDDu;
          testVa[15] = 0x11223344u;
          Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)testVa, 4096u);
          Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)dstVa, 4096u);

          AcAdrenoBlit2DReq rotReq = copyReq;
          rotReq.flags             = (1u << kAcAdrenoBlitRotateShift);
          mRot90IsCcw              = false;
          emitBlit2DLocked (rotReq);
          emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpEventWrite, 4u));
          emitRing (Adreno::kPm4EventCacheFlushTs | Adreno::kPm4EventWriteIrq);
          emitRing ((uint32_t)(fenceIova & 0xFFFFFFFFULL));
          emitRing ((uint32_t)(fenceIova >> 32));
          emitRing (3u);

          if (flushAndWaitIdle (200u)) {
            Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)dstVa, 4096u);
            uint32_t cwPx  = dstVa[15];      // (x=15, y=0)
            uint32_t ccwPx = dstVa[15 * 16]; // (x=0, y=15)
            mRot90IsCcw    = (cwPx != 0xAABBCCDDu) && (ccwPx == 0xAABBCCDDu);
            IOLog ("AcQcomAdreno: 2D ROTATE90 CALIBRATED (cw=0x%08x ccw=0x%08x isCcw=%d)\n", cwPx, ccwPx,
                   mRot90IsCcw ? 1 : 0);

            // Verify tiled 90-CW rotation math (8x8 tiles on 16x16 buffer):
            // src(0,0)->dst(15,0), src(15,0)->dst(15,15), src(0,15)->dst(0,0).
            memset (testVa, 0, 4096u);
            memset (dstVa, 0, 4096u);
            testVa[0]       = 0xAABBCCDDu; // (0,0) -> dst(15,0) = dstVa[15]
            testVa[15]      = 0x11223344u; // (15,0) -> dst(15,15) = dstVa[255]
            testVa[15 * 16] = 0x55667788u; // (0,15) -> dst(0,0) = dstVa[0]
            Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)testVa, 4096u);
            Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)dstVa, 4096u);
            emitBlit2DLocked (rotReq, 8u, 8u);
            emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpEventWrite, 4u));
            emitRing (Adreno::kPm4EventCacheFlushTs | Adreno::kPm4EventWriteIrq);
            emitRing ((uint32_t)(fenceIova & 0xFFFFFFFFULL));
            emitRing ((uint32_t)(fenceIova >> 32));
            emitRing (3u);
            if (flushAndWaitIdle (200u)) {
              Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)dstVa, 4096u);
              bool tiledOk = (dstVa[15] == 0xAABBCCDDu) && (dstVa[255] == 0x11223344u) && (dstVa[0] == 0x55667788u);
              IOLog ("AcQcomAdreno: 2D ROTATE90 TILED SELF-TEST %s (d0=0x%08x d15=0x%08x d255=0x%08x)\n",
                     tiledOk ? "PASSED" : "FAILED", dstVa[0], dstVa[15], dstVa[255]);
            }
          }
        }
        mSmmu.unmapGpuBuffer (kGpuTest2dDstIova, 4096u);
      }
      dstDesc->complete ();
    }
    if (dstDesc != nullptr) {
      dstDesc->release ();
    }
  }

  mSmmu.unmapGpuBuffer (kGpuTest2dIova, 4096u);
  testDesc->complete ();
  testDesc->release ();

  return pass;
}

bool
AcQcomAdreno::runSelfTest ()
{
  memset (const_cast<uint32_t *> (mScratchVirt), 0, 64u);
  Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)mScratchVirt, 64u);
  uint32_t irqBefore = mIrqCount;

  // Packet 1: CP_MEM_WRITE two magic dwords to scratch[0..1].
  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpMemWrite, 4u));
  emitRing ((uint32_t)(kGpuScratchIova & 0xFFFFFFFFULL));
  emitRing ((uint32_t)(kGpuScratchIova >> 32));
  emitRing (kSelfTestMagic0);
  emitRing (kSelfTestMagic1);

  // Packet 2: CP_EVENT_WRITE CACHE_FLUSH_TS | IRQ writing fence=1 to scratch[4].
  uint64_t fenceIova = kGpuScratchIova + 16ULL;
  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpEventWrite, 4u));
  emitRing (Adreno::kPm4EventCacheFlushTs | Adreno::kPm4EventWriteIrq);
  emitRing ((uint32_t)(fenceIova & 0xFFFFFFFFULL));
  emitRing ((uint32_t)(fenceIova >> 32));
  emitRing (kSelfTestFence);

  bool idleOk = flushAndWaitIdle (200u);
  for (uint32_t i = 0; (i < 50u) && (mIrqCount == irqBefore); i++) {
    IODelay (100);
  }

  Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)mScratchVirt, 64u);
  Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)mShadowVirt, 64u);

  uint32_t m0       = mScratchVirt[0];
  uint32_t m1       = mScratchVirt[1];
  uint32_t fence    = mScratchVirt[4];
  uint32_t shadowRp = mShadowVirt[0];
  uint32_t irqDelta = mIrqCount - irqBefore;

  bool pass = idleOk && (m0 == kSelfTestMagic0) && (m1 == kSelfTestMagic1) && (fence == kSelfTestFence);
  IOLog ("AcQcomAdreno: SELF-TEST %s (magic=0x%08x/0x%08x fence=%u shadowRptr=%u rptr=%u irqDelta=%u lastInt=0x%08x)\n",
         pass ? "PASSED" : "FAILED", m0, m1, fence, shadowRp, gpuRd32 (Adreno::kRegCpRbRptr), irqDelta, mLastIrqStatus);

  if (pass) {
    mCompletedFence = 1ULL;
    mNextFence      = 2ULL;
    mTest2dPassed   = run2DSelfTest ();
    if (mTest2dCopyPass) {
      mCompletedFence = 3ULL;
      mNextFence      = 4ULL;
    } else if (mTest2dPassed) {
      mCompletedFence = 2ULL;
      mNextFence      = 4ULL;
    } else {
      mNextFence = 4ULL;
    }
  }
  return pass;
}

void
AcQcomAdreno::getDeviceInfo (AcAdrenoDeviceInfo *outInfo)
{
  memset (outInfo, 0, sizeof (*outInfo));
  outInfo->abiVersion    = kAcAdrenoAbiVersion;
  outInfo->chipId        = mChipId;
  outInfo->gmemSizeBytes = kA690GmemBytes;
  outInfo->maxFreqMhz    = 680u;
  if (mHwReady) {
    outInfo->flags |= kAcAdrenoInfoHwReady;
  }
  if (mZapLoaded) {
    outInfo->flags |= kAcAdrenoInfoZapLoaded;
  }
  if (mTest2dPassed) {
    outInfo->flags |= kAcAdrenoInfoTest2DPass;
  }
  if (mTest2dCopyPass) {
    outInfo->flags |= kAcAdrenoInfoCopy2DPass;
  }
  updateCompletedFence ();
  outInfo->completedFence = mCompletedFence;
  outInfo->submittedFence = (mNextFence > 0ULL) ? (mNextFence - 1ULL) : 0ULL;
  outInfo->irqCount       = mIrqCount;
  outInfo->registryId     = getRegistryEntryID ();
}

IOReturn
AcQcomAdreno::submitIndirectBuffer (uint64_t ibIova, uint32_t ibDwords, bool wait, uint64_t *outFence)
{
  AcAdrenoIbEntry entry = {ibIova, ibDwords, 0u};
  return submitIndirectBuffers (&entry, 1u, wait, outFence);
}

IOReturn
AcQcomAdreno::submitIndirectBuffers (const AcAdrenoIbEntry *entries, uint32_t count, bool wait, uint64_t *outFence)
{
  if (!mHwReady || (mRingLock == nullptr) || (entries == nullptr) || (count == 0u) || (count > kAcAdrenoMaxBatchIBs)) {
    return kIOReturnBadArgument;
  }
  for (uint32_t i = 0; i < count; i++) {
    if ((entries[i].ibGpuIova == 0ULL) || (entries[i].ibDwords == 0u) || ((entries[i].ibGpuIova & 3ULL) != 0ULL)) {
      return kIOReturnBadArgument;
    }
  }

  uint32_t neededDwords = (count * 4u) + 16u;

  IOLockLock (mRingLock);
  if (mCpErrorSeen && !recoverFromFaultLocked ()) {
    IOLockUnlock (mRingLock);
    return kIOReturnDeviceError;
  }
  if (!ensureRingSpaceLocked (neededDwords)) {
    if (!recoverFromFaultLocked () || !ensureRingSpaceLocked (neededDwords)) {
      IOLockUnlock (mRingLock);
      return mCpErrorSeen ? kIOReturnDeviceError : kIOReturnTimeout;
    }
  }
  uint64_t fence = mNextFence++;

  // Invalidate GPU UCHE/CP caches before consuming newly flushed userspace command streams.
  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpEventWrite, 1u));
  emitRing (Adreno::kPm4EventCacheInvalidate);
  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpWaitForIdle, 0u));

  for (uint32_t i = 0; i < count; i++) {
    uint64_t ibIova = entries[i].ibGpuIova;
    emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpIndirectBuffer, 3u));
    emitRing ((uint32_t)(ibIova & 0xFFFFFFFFULL));
    emitRing ((uint32_t)(ibIova >> 32));
    emitRing (entries[i].ibDwords);
  }

  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpWaitForIdle, 0u));

  uint64_t fenceIova = kGpuScratchIova + 16ULL;
  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpEventWrite, 4u));
  emitRing (Adreno::kPm4EventCacheFlushTs | Adreno::kPm4EventWriteIrq);
  emitRing ((uint32_t)(fenceIova & 0xFFFFFFFFULL));
  emitRing ((uint32_t)(fenceIova >> 32));
  emitRing ((uint32_t)(fence & 0xFFFFFFFFULL));

  kickRingLocked ();
  IOLockUnlock (mRingLock);

  if (outFence != nullptr) {
    *outFence = fence;
  }

  if (wait) {
    uint64_t completed = 0;
    IOReturn wr        = waitFence (fence, 1000u, &completed);
    if ((wr != kIOReturnSuccess) && (mRingLock != nullptr)) {
      IOLockLock (mRingLock);
      recoverFromFaultLocked ();
      IOLockUnlock (mRingLock);
    }
    return wr;
  }
  return kIOReturnSuccess;
}

IOReturn
AcQcomAdreno::submitBlit2D (const AcAdrenoBlit2DReq &req, uint64_t *outFence)
{
  if (!mHwReady || (mRingLock == nullptr) || (req.width == 0u) || (req.height == 0u) || (req.dstIova == 0ULL) ||
      ((req.dstIova & 63ULL) != 0ULL) || ((req.dstPitch & 63u) != 0u) || (req.dstPitch == 0u)) {
    return kIOReturnBadArgument;
  }
  if (req.op == kAcAdrenoBlitOpCopy) {
    if ((req.srcIova == 0ULL) || ((req.srcIova & 15ULL) != 0ULL) || ((req.srcPitch & 63u) != 0u) ||
        (req.srcWidth == 0u) || (req.srcHeight == 0u)) {
      return kIOReturnBadArgument;
    }
  } else if (req.op != kAcAdrenoBlitOpFill) {
    return kIOReturnBadArgument;
  }

  IOLockLock (mRingLock);
  if (mCpErrorSeen && !recoverFromFaultLocked ()) {
    IOLockUnlock (mRingLock);
    return kIOReturnDeviceError;
  }
  uint32_t neededDwords = calcBlit2DDwords (req);
  if (!ensureRingSpaceLocked (neededDwords)) {
    if (!recoverFromFaultLocked () || !ensureRingSpaceLocked (neededDwords)) {
      IOLockUnlock (mRingLock);
      return mCpErrorSeen ? kIOReturnDeviceError : kIOReturnTimeout;
    }
  }
  uint64_t fence = mNextFence++;

  emitBlit2DLocked (req);

  uint64_t fenceIova = kGpuScratchIova + 16ULL;
  emitRing (Adreno::Pm4Pkt7 (Adreno::kPm4CpEventWrite, 4u));
  emitRing (Adreno::kPm4EventCacheFlushTs | Adreno::kPm4EventWriteIrq);
  emitRing ((uint32_t)(fenceIova & 0xFFFFFFFFULL));
  emitRing ((uint32_t)(fenceIova >> 32));
  emitRing ((uint32_t)(fence & 0xFFFFFFFFULL));

  kickRingLocked ();
  IOLockUnlock (mRingLock);

  if (outFence != nullptr) {
    *outFence = fence;
  }

  if ((req.flags & kAcAdrenoSubmitWait) != 0u) {
    uint64_t completed = 0;
    return waitFence (fence, 1000u, &completed);
  }
  return kIOReturnSuccess;
}

IOReturn
AcQcomAdreno::waitFence (uint64_t targetFence, uint32_t timeoutMs, uint64_t *outCompleted)
{
  if (!mHwReady || (mFenceLock == nullptr)) {
    return kIOReturnNotReady;
  }
  if (mCpErrorSeen) {
    if (outCompleted != nullptr) {
      *outCompleted = mCompletedFence;
    }
    return kIOReturnDeviceError;
  }

  if (timeoutMs == 0u) {
    timeoutMs = 1000u;
  }
  if (timeoutMs > 10000u) {
    timeoutMs = 10000u;
  }

  uint64_t deadlineAbs = 0;
  clock_interval_to_deadline (timeoutMs, kMillisecondScale, &deadlineAbs);

  // Fast spin-poll for short GPU draws (typically 50-300 us) before sleeping to avoid
  // multi-millisecond scheduler wakeup latency on every Metal command buffer commit.
  for (uint32_t spin = 0; spin < 40u; spin++) {
    updateCompletedFence ();
    if (mCompletedFence >= targetFence) {
      if (outCompleted != nullptr) {
        *outCompleted = mCompletedFence;
      }
      return kIOReturnSuccess;
    }
    if (mCpErrorSeen) {
      if (outCompleted != nullptr) {
        *outCompleted = mCompletedFence;
      }
      return kIOReturnDeviceError;
    }
    IODelay (10u);
  }

  for (;;) {
    updateCompletedFence ();
    IOLockLock (mFenceLock);
    uint64_t cur = mCompletedFence;
    if (cur >= targetFence) {
      IOLockUnlock (mFenceLock);
      if (outCompleted != nullptr) {
        *outCompleted = cur;
      }
      return kIOReturnSuccess;
    }
    if (mCpErrorSeen) {
      IOLockUnlock (mFenceLock);
      if (outCompleted != nullptr) {
        *outCompleted = cur;
      }
      return kIOReturnDeviceError;
    }

    uint64_t nowAbs = 0;
    clock_get_uptime (&nowAbs);
    if (nowAbs >= deadlineAbs) {
      IOLockUnlock (mFenceLock);
      if (outCompleted != nullptr) {
        *outCompleted = cur;
      }
      return kIOReturnTimeout;
    }

    // Sleep up to 50 ms waiting for GPU CACHE_FLUSH_TS IRQ wakeup (avoids 1 kHz wakeups EXC_RESOURCE).
    uint64_t stepDeadline = 0;
    clock_interval_to_deadline (50u, kMillisecondScale, &stepDeadline);
    if (stepDeadline > deadlineAbs) {
      stepDeadline = deadlineAbs;
    }
    IOLockSleepDeadline (mFenceLock, const_cast<uint64_t *> (&mCompletedFence), stepDeadline, THREAD_ABORTSAFE);
    IOLockUnlock (mFenceLock);
  }
}

void
AcQcomAdreno::recoverIfStuck (uint64_t targetFence, const char *reason)
{
  if (!mHwReady || (mRingLock == nullptr)) {
    return;
  }
  IOLockLock (mRingLock);
  updateCompletedFence ();
  if (mCpErrorSeen || (mCompletedFence < targetFence)) {
    gpuWr32 (Adreno::kRegCpSqeStatAddr, 1u);
    uint32_t sqeStat = gpuRd32 (Adreno::kRegCpSqeStatData);
    IOLog ("AcQcomAdreno: stuck[%s] target=%llu comp=%llu rptr=%u wptr=%u rbbm=0x%08x int0=0x%08x cpInt=0x%08x "
           "sqeOp=0x%08x fault=0x%08x\n",
           reason ? reason : "wait", (unsigned long long)targetFence, (unsigned long long)mCompletedFence,
           gpuRd32 (Adreno::kRegCpRbRptr), mRingWptr, gpuRd32 (Adreno::kRegRbbmStatus),
           gpuRd32 (Adreno::kRegRbbmInt0Status), gpuRd32 (Adreno::kRegCpInterruptStatus), sqeStat,
           gpuRd32 (Adreno::kRegCpHwFault));
    mSmmu.dumpFaults (reason ? reason : "stuck");
    recoverFromFaultLocked ();
  }
  IOLockUnlock (mRingLock);
}

IOReturn
AcQcomAdreno::blitMemoryDescriptors (IOMemoryDescriptor *srcDesc, IOMemoryDescriptor *dstDesc,
                                     AcAdrenoBlit2DReq *reqTemplate)
{
  if (!mHwReady || !mTest2dCopyPass || (dstDesc == nullptr) || (reqTemplate == nullptr)) {
    return kIOReturnNotReady;
  }
  if ((reqTemplate->op == kAcAdrenoBlitOpCopy) && (srcDesc == nullptr)) {
    return kIOReturnBadArgument;
  }

  uint64_t dstSize = ((uint64_t)dstDesc->getLength () + 0xFFFULL) & ~0xFFFULL;
  uint64_t dstIova = 0ULL;
  bool     dstTemp = false;
  if ((dstDesc == mCachedBlitDst) && (mCachedBlitDstIova != 0ULL) && (mCachedBlitDstSize == dstSize)) {
    dstIova = mCachedBlitDstIova;
  } else {
    dstIova = mSmmu.allocGpuIova (dstSize);
    if (dstIova == 0ULL) {
      return kIOReturnNoSpace;
    }
    if (!mSmmu.mapGpuBuffer (dstDesc, dstIova, dstSize, false, false)) {
      mSmmu.freeGpuIova (dstIova, dstSize);
      return kIOReturnVMError;
    }
    if (mCachedBlitDst == nullptr) {
      dstDesc->retain ();
      mCachedBlitDst     = dstDesc;
      mCachedBlitDstIova = dstIova;
      mCachedBlitDstSize = dstSize;
    } else {
      dstTemp = true;
    }
  }

  uint64_t srcSize = 0ULL;
  uint64_t srcIova = 0ULL;
  bool     srcTemp = false;
  if (reqTemplate->op == kAcAdrenoBlitOpCopy) {
    srcSize = ((uint64_t)srcDesc->getLength () + 0xFFFULL) & ~0xFFFULL;
    for (uint32_t i = 0; i < kBlitSrcCacheSlots; i++) {
      if ((mCachedBlitSrc[i].desc == srcDesc) && (mCachedBlitSrc[i].iova != 0ULL) &&
          (mCachedBlitSrc[i].size == srcSize)) {
        srcIova = mCachedBlitSrc[i].iova;
        break;
      }
    }
    if (srcIova == 0ULL) {
      srcIova = mSmmu.allocGpuIova (srcSize);
      if ((srcIova == 0ULL) || !mSmmu.mapGpuBuffer (srcDesc, srcIova, srcSize, false, false)) {
        if (srcIova != 0ULL) {
          mSmmu.freeGpuIova (srcIova, srcSize);
        }
        if (dstTemp) {
          mSmmu.unmapGpuBuffer (dstIova, dstSize);
          mSmmu.freeGpuIova (dstIova, dstSize);
        }
        return kIOReturnVMError;
      }
      // Cache up to 4 full-screen swap surfaces (double/triple/quad buffering) to avoid PTE thrashing.
      uint32_t slot = mCachedBlitSrcNext % kBlitSrcCacheSlots;
      mCachedBlitSrcNext++;
      if (mCachedBlitSrc[slot].desc != nullptr) {
        if (mCachedBlitSrc[slot].iova != 0ULL) {
          mSmmu.unmapGpuBuffer (mCachedBlitSrc[slot].iova, mCachedBlitSrc[slot].size);
          mSmmu.freeGpuIova (mCachedBlitSrc[slot].iova, mCachedBlitSrc[slot].size);
        }
        mCachedBlitSrc[slot].desc->release ();
      }
      srcDesc->retain ();
      mCachedBlitSrc[slot].desc = srcDesc;
      mCachedBlitSrc[slot].iova = srcIova;
      mCachedBlitSrc[slot].size = srcSize;
    }
  }

  AcAdrenoBlit2DReq req = *reqTemplate;
  req.dstIova           = dstIova;
  req.srcIova           = srcIova;
  req.flags |= kAcAdrenoSubmitWait;

  IOReturn kr = submitBlit2D (req, nullptr);

  if (srcTemp && (srcIova != 0ULL)) {
    mSmmu.unmapGpuBuffer (srcIova, srcSize);
    mSmmu.freeGpuIova (srcIova, srcSize);
  }
  if (dstTemp) {
    mSmmu.unmapGpuBuffer (dstIova, dstSize);
    mSmmu.freeGpuIova (dstIova, dstSize);
  }
  return kr;
}

IOReturn
AcQcomAdreno::callPlatformFunction (const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                    void *param3, void *param4)
{
  if ((functionName != nullptr) && functionName->isEqualTo ("AcAdrenoBlitMemDesc")) {
    return blitMemoryDescriptors (reinterpret_cast<IOMemoryDescriptor *> (param1),
                                  reinterpret_cast<IOMemoryDescriptor *> (param2),
                                  reinterpret_cast<AcAdrenoBlit2DReq *> (param3));
  }
  return IOAccelerator::callPlatformFunction (functionName, waitForFunction, param1, param2, param3, param4);
}

IOReturn
AcQcomAdreno::newUserClient (task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                             IOUserClient **handler)
{
  if (handler == nullptr) {
    return kIOReturnBadArgument;
  }

  IOAccelQcomAdrenoUserClient *client = OSTypeAlloc (IOAccelQcomAdrenoUserClient);
  if (client == nullptr) {
    return kIOReturnNoMemory;
  }

  if (!client->initWithTask (owningTask, securityID, type, properties)) {
    client->release ();
    return kIOReturnError;
  }

  if (!client->attach (this)) {
    client->release ();
    return kIOReturnError;
  }

  if (!client->start (this)) {
    client->detach (this);
    client->release ();
    return kIOReturnError;
  }

  *handler = client;
  return kIOReturnSuccess;
}

bool
AcQcomAdreno::start (IOService *provider)
{
  if (!IOAccelerator::start (provider)) {
    return false;
  }

  IOLog ("AcQcomAdreno: starting Adreno GPU bringup\n");

  mRingLock  = IOLockAlloc ();
  mFenceLock = IOLockAlloc ();
  if ((mRingLock == nullptr) || (mFenceLock == nullptr)) {
    cleanupResources ();
    return false;
  }

  // Publish Metal plugin discovery & IOAccelerator properties.
  setProperty ("MetalPluginName", "AcAdrenoMetal");
  setProperty ("MetalPluginClassName", "AcAdrenoMetalDevice");
  setProperty ("IOMatchCategory", "IOAccelerator");
  setProperty ("IOUserClientClass", "IOAccelQcomAdrenoUserClient");
  setProperty ("model", "Qualcomm Adreno 690");
  setProperty ("VRAM,totalMB", 2048u, 32u);

  // Map primary GPU MMIO (reg[0] from AppleARMIODevice).
  mGpuMap = provider->mapDeviceMemoryWithIndex (0);
  if (mGpuMap == nullptr) {
    IOLog ("AcQcomAdreno: failed to map GPU MMIO (index 0)\n");
    cleanupResources ();
    return false;
  }
  mGpuBase             = reinterpret_cast<volatile uint8_t *> (mGpuMap->getVirtualAddress ());
  uint64_t gpuBasePhys = (uint64_t)mGpuMap->getPhysicalAddress ();

  // Read platform sub-block addresses from ADT properties.
  uint64_t gmuPhys = 0, gmuSize = 0;
  uint64_t rsccPhys = 0, rsccSize = 0;
  uint64_t pdcPhys = 0, pdcSize = 0;
  uint64_t gpuccPhys = 0, gpuccSize = 0;
  uint64_t smmuPhys = 0, smmuSize = 0;
  uint64_t cmdDbPhys = 0, cmdDbSize = 0;
  uint64_t pilPhys = 0, pilSize = 0;

  if (!ReadPropRegPair (provider, "gmu-reg", &gmuPhys, &gmuSize) ||
      !ReadPropRegPair (provider, "rscc-reg", &rsccPhys, &rsccSize) ||
      !ReadPropRegPair (provider, "pdc-reg", &pdcPhys, &pdcSize) ||
      !ReadPropRegPair (provider, "gpucc-reg", &gpuccPhys, &gpuccSize) ||
      !ReadPropRegPair (provider, "smmu-reg", &smmuPhys, &smmuSize) ||
      !ReadPropRegPair (provider, "cmd-db-reg", &cmdDbPhys, &cmdDbSize)) {
    IOLog ("AcQcomAdreno: missing required ADT sub-block reg properties\n");
    cleanupResources ();
    return false;
  }
  (void)ReadPropRegPair (provider, "pil-gpu-reg", &pilPhys, &pilSize);
  uint64_t chipId = 0x06090000ULL;
  (void)ReadPropU64 (provider, "chip-id", &chipId);
  mChipId = (uint32_t)chipId;

  // Read ADT-injected firmware binaries.
  OSData *sqeData = OSDynamicCast (OSData, provider->getProperty ("sqe-firmware"));
  OSData *gmuData = OSDynamicCast (OSData, provider->getProperty ("gmu-firmware"));
  OSData *zapData = OSDynamicCast (OSData, provider->getProperty ("zap-firmware"));

  IOLog ("AcQcomAdreno: chip=0x%08x gpu=0x%llx gmu=0x%llx gpucc=0x%llx smmu=0x%llx fw(sqe=%u gmu=%u zap=%u)\n", mChipId,
         (unsigned long long)gpuBasePhys, (unsigned long long)gmuPhys, (unsigned long long)gpuccPhys,
         (unsigned long long)smmuPhys, sqeData ? sqeData->getLength () : 0u, gmuData ? gmuData->getLength () : 0u,
         zapData ? zapData->getLength () : 0u);

  if ((sqeData == nullptr) || (sqeData->getLength () == 0u) || (gmuData == nullptr) || (gmuData->getLength () == 0u)) {
    IOLog ("AcQcomAdreno: sqe-firmware or gmu-firmware missing from ADT; skipping HW init\n");
    registerService ();
    return true;
  }

  // Stage 1: Parse Qualcomm Command DB (cleanly exits on QEMU/non-QCOM hosts).
  if (!mCmdDb.init (cmdDbPhys, cmdDbSize)) {
    IOLog ("AcQcomAdreno: cmd_db unavailable; skipping HW bringup\n");
    registerService ();
    return true;
  }

  // Stage 2: Enable GCC GPU clocks + GPUCC CX GDSC & clocks.
  enableGccGpuClocks ();
  if (!mGpucc.init (gpuccPhys, gpuccSize) || !mGpucc.enableClocks ()) {
    IOLog ("AcQcomAdreno: gpucc bringup failed\n");
    cleanupResources ();
    return false;
  }

  // Stage 3: Initialize dedicated gpu_smmu (CB0=GPU, CB1=GMU).
  if (!mSmmu.init (smmuPhys, smmuSize)) {
    IOLog ("AcQcomAdreno: gpu_smmu bringup failed\n");
    cleanupResources ();
    return false;
  }

  // Stage 4: Attach GPU SPI 300 interrupt handler.
  mWorkLoop = IOWorkLoop::workLoop ();
  if (mWorkLoop != nullptr) {
    mIrqSource = IOInterruptEventSource::interruptEventSource (this, &AcQcomAdreno::irqTrampoline, provider, 0);
    if (mIrqSource != nullptr) {
      if (mWorkLoop->addEventSource (mIrqSource) == kIOReturnSuccess) {
        mIrqSource->enable ();
        IOLog ("AcQcomAdreno: GPU IRQ 0 hooked and enabled\n");
      } else {
        mIrqSource->release ();
        mIrqSource = nullptr;
      }
    }
  }

  // Stage 5: Initialize GMU, load a660_gmu.bin, boot Cortex-M3, run HFI handshake, vote GX rail.
  if (!mGmu.init (gpuBasePhys, gmuPhys, gmuSize, rsccPhys, rsccSize, pdcPhys, pdcSize, &mSmmu, &mCmdDb) ||
      !mGmu.bootAndStartHfi (reinterpret_cast<const uint8_t *> (gmuData->getBytesNoCopy ()), gmuData->getLength (),
                             mGpuBase)) {
    IOLog ("AcQcomAdreno: GMU bringup failed\n");
    registerService ();
    return true;
  }

  // Stage 6: Map SQE, Ringbuffer, Shadow, and Scratch in GPU CB0, run hwInit + Zap Shader + Self-Test.
  if (!allocAndMapGpuBuffers (reinterpret_cast<const uint8_t *> (sqeData->getBytesNoCopy ()), sqeData->getLength ())) {
    registerService ();
    return true;
  }

  const uint8_t *zapPtr =
    (zapData != nullptr) ? reinterpret_cast<const uint8_t *> (zapData->getBytesNoCopy ()) : nullptr;
  uint32_t zapLen = (zapData != nullptr) ? zapData->getLength () : 0u;
  if (hwInit (zapPtr, zapLen, pilPhys, pilSize)) {
    mHwReady = runSelfTest ();
    setProperty ("AcAdrenoHwReady", mHwReady);
    setProperty ("AcAdrenoZapLoaded", mZapLoaded);
    setProperty ("AcAdreno2DReady", mTest2dPassed);
    if (!mHwReady && mGxAwake) {
      mGmu.clearOobGpu ();
      mGxAwake = false;
    }
  }

  registerService ();
  return true;
}

void
AcQcomAdreno::cleanupResources ()
{
  if (mGxAwake) {
    mGmu.clearOobGpu ();
    mGxAwake = false;
  }
  if (mIrqSource != nullptr) {
    mIrqSource->disable ();
    if (mWorkLoop != nullptr) {
      mWorkLoop->removeEventSource (mIrqSource);
    }
    mIrqSource->release ();
    mIrqSource = nullptr;
  }
  if (mWorkLoop != nullptr) {
    mWorkLoop->release ();
    mWorkLoop = nullptr;
  }
  if (mScratchDesc != nullptr) {
    mScratchDesc->complete ();
    mScratchDesc->release ();
    mScratchDesc = nullptr;
    mScratchVirt = nullptr;
  }
  if (mShadowDesc != nullptr) {
    mShadowDesc->complete ();
    mShadowDesc->release ();
    mShadowDesc = nullptr;
    mShadowVirt = nullptr;
  }
  if (mRingDesc != nullptr) {
    mRingDesc->complete ();
    mRingDesc->release ();
    mRingDesc = nullptr;
    mRingVirt = nullptr;
  }
  if (mSqeDesc != nullptr) {
    mSqeDesc->complete ();
    mSqeDesc->release ();
    mSqeDesc = nullptr;
  }

  for (uint32_t i = 0; i < kBlitSrcCacheSlots; i++) {
    if (mCachedBlitSrc[i].desc != nullptr) {
      if (mCachedBlitSrc[i].iova != 0ULL) {
        mSmmu.unmapGpuBuffer (mCachedBlitSrc[i].iova, mCachedBlitSrc[i].size);
        mSmmu.freeGpuIova (mCachedBlitSrc[i].iova, mCachedBlitSrc[i].size);
        mCachedBlitSrc[i].iova = 0ULL;
        mCachedBlitSrc[i].size = 0ULL;
      }
      mCachedBlitSrc[i].desc->release ();
      mCachedBlitSrc[i].desc = nullptr;
    }
  }

  if (mCachedBlitDst != nullptr) {
    if (mCachedBlitDstIova != 0ULL) {
      mSmmu.unmapGpuBuffer (mCachedBlitDstIova, mCachedBlitDstSize);
      mSmmu.freeGpuIova (mCachedBlitDstIova, mCachedBlitDstSize);
      mCachedBlitDstIova = 0ULL;
      mCachedBlitDstSize = 0ULL;
    }
    mCachedBlitDst->release ();
    mCachedBlitDst = nullptr;
  }

  mGmu.cleanup ();
  mSmmu.cleanup ();
  mGpucc.cleanup ();
  mCmdDb.cleanup ();

  mGpuBase = nullptr;
  if (mGpuMap != nullptr) {
    mGpuMap->release ();
    mGpuMap = nullptr;
  }
  if (mFenceLock != nullptr) {
    IOLockFree (mFenceLock);
    mFenceLock = nullptr;
  }
  if (mRingLock != nullptr) {
    IOLockFree (mRingLock);
    mRingLock = nullptr;
  }
}

void
AcQcomAdreno::stop (IOService *provider)
{
  cleanupResources ();
  IOAccelerator::stop (provider);
}

void
AcQcomAdreno::free ()
{
  cleanupResources ();
  IOAccelerator::free ();
}
