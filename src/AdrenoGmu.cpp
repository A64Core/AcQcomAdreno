/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * Based on Linux drivers/gpu/drm/msm/adreno/a6xx_gmu.c and a6xx_hfi.c:
 *   Copyright (c) 2017-2019, The Linux Foundation. All rights reserved.
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "AdrenoRegs.h"

#include <string.h>

namespace Adreno {

namespace {

// GMU memory map in GMU CB (32-bit Cortex-M3 IOVA space)
static constexpr uint64_t kGmuIcacheIova = 0x00004000ULL;
static constexpr uint64_t kGmuIcacheSize = 0x003FC000ULL; // 4 MiB - 16 KiB (covers a660_gmu.bin blocks <= 0x308000)
static constexpr uint64_t kGmuDummyIova  = 0x60000000ULL;
static constexpr uint64_t kGmuDummySize  = 0x00004000ULL; // 16 KiB
static constexpr uint64_t kGmuLogIova    = 0x60010000ULL;
static constexpr uint64_t kGmuLogSize    = 0x00004000ULL; // 16 KiB
static constexpr uint64_t kGmuHfiIova    = 0x60020000ULL;
static constexpr uint64_t kGmuHfiSize    = 0x00004000ULL; // 16 KiB (1 header page + 3 queue pages)
static constexpr uint64_t kGmuDebugIova  = 0x60400000ULL;
static constexpr uint64_t kGmuDebugSize  = 0x00007000ULL; // 7 * 4 KiB

// HFI protocol constants (A660/A690 non-legacy)
static constexpr uint32_t kHfiMaxQueues      = 3u;
static constexpr uint32_t kHfiCmdQueue       = 0u;
static constexpr uint32_t kHfiRespQueue      = 1u;
static constexpr uint32_t kHfiMsgCmd         = 0u;
static constexpr uint32_t kHfiF2hMsgError    = 100u;
static constexpr uint32_t kHfiH2fMsgBwTable  = 3u;
static constexpr uint32_t kHfiH2fMsgPerfTbl  = 4u;
static constexpr uint32_t kHfiH2fMsgStart    = 10u;
static constexpr uint32_t kHfiH2fMsgCoreFw   = 14u;
static constexpr uint32_t kHfiH2fMsgPerfVote = 30u;

static constexpr uint32_t kGmuIntrMsgq     = (1u << 0);
static constexpr uint32_t kGmuIntrCm3Fault = (1u << 23);

// Non-legacy OOB_GPU_SET bits (a660/a690)
static constexpr uint32_t kGmuOobGpuSetBit = (1u << 30);
static constexpr uint32_t kGmuOobGpuAckBit = (1u << 31);
static constexpr uint32_t kGmuOobGpuClrBit = (1u << 31);

struct __attribute__ ((packed)) GmuFwBlock {
  uint32_t addr;
  uint32_t size;
  uint32_t type;
  uint32_t value;
  uint32_t data[];
};

struct __attribute__ ((packed)) HfiQueueTableHeader {
  uint32_t version;
  uint32_t size;
  uint32_t qhdr0Offset;
  uint32_t qhdrSize;
  uint32_t numQueues;
  uint32_t activeQueues;
};

struct __attribute__ ((packed)) HfiQueueHeader {
  uint32_t status;
  uint32_t iova;
  uint32_t type;
  uint32_t size;
  uint32_t msgSize;
  uint32_t dropped;
  uint32_t rxWatermark;
  uint32_t txWatermark;
  uint32_t rxRequest;
  uint32_t txRequest;
  uint32_t readIndex;
  uint32_t writeIndex;
};

struct __attribute__ ((packed)) HfiMsgResponse {
  uint32_t header;
  uint32_t retHeader;
  uint32_t error;
  uint32_t payload[16];
};

struct __attribute__ ((packed)) HfiPerfGxLevel {
  uint32_t vote;
  uint32_t acd;
  uint32_t freq;
};

struct __attribute__ ((packed)) HfiPerfLevel {
  uint32_t vote;
  uint32_t freq;
};

struct __attribute__ ((packed)) HfiMsgPerfTable {
  uint32_t       header;
  uint32_t       numGpuLevels;
  uint32_t       numGmuLevels;
  HfiPerfGxLevel gxVotes[16];
  HfiPerfLevel   cxVotes[4];
};

struct __attribute__ ((packed)) HfiMsgBwTable {
  uint32_t header;
  uint32_t bwLevelNum;
  uint32_t cnocCmdsNum;
  uint32_t ddrCmdsNum;
  uint32_t cnocWaitBitmask;
  uint32_t ddrWaitBitmask;
  uint32_t cnocCmdsAddrs[6];
  uint32_t cnocCmdsData[2][6];
  uint32_t ddrCmdsAddrs[8];
  uint32_t ddrCmdsData[16][8];
};

struct __attribute__ ((packed)) HfiMsgCoreFwStart {
  uint32_t header;
  uint32_t handle;
};

struct __attribute__ ((packed)) HfiMsgStart {
  uint32_t header;
};

struct __attribute__ ((packed)) HfiMsgGxBwPerfVote {
  uint32_t header;
  uint32_t ackType;
  uint32_t freq;
  uint32_t bw;
};

// SC8280XP GPU & GMU OPP tables (kHz and RPMH_REGULATOR_LEVEL_*)
static const uint32_t kGpuOppFreqKhz[] = {0u, 270000u, 410000u, 500000u, 547000u, 606000u, 640000u, 655000u, 690000u};
static const uint32_t kGpuOppLevels[]  = {0u, 64u, 128u, 192u, 224u, 256u, 320u, 384u, 416u};

static const uint32_t kGmuOppFreqKhz[] = {0u, 200000u, 500000u};
static const uint32_t kGmuOppLevels[]  = {0u, 48u, 128u};

static bool
MapMmioRegion (uint64_t phys, uint64_t size, IOMemoryDescriptor **outDesc, IOMemoryMap **outMap,
               volatile uint8_t **outBase)
{
  IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress (phys, size, kIODirectionInOut);
  if (desc == nullptr) {
    return false;
  }
  IOMemoryMap *map = desc->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
  if (map == nullptr) {
    desc->release ();
    return false;
  }
  *outDesc = desc;
  *outMap  = map;
  *outBase = reinterpret_cast<volatile uint8_t *> (map->getVirtualAddress ());
  return true;
}

static bool
CopyFwBlockToBo (GmuBo &bo, const GmuFwBlock *blk)
{
  if ((bo.virt == nullptr) || (blk->addr < bo.iova) || ((uint64_t)blk->addr + blk->size > bo.iova + bo.size)) {
    return false;
  }
  uint64_t off = blk->addr - bo.iova;
  memcpy (bo.virt + off, blk->data, blk->size);
  CleanVa ((uint64_t)(uintptr_t)(bo.virt + off), blk->size);
  return true;
}

} // namespace

uint32_t
Gmu::rd32 (uint32_t gpuDwordOff) const
{
  uint32_t byteOff = (gpuDwordOff << 2) - mMmioOff;
  return *(volatile uint32_t *)(mGmuBase + byteOff);
}

void
Gmu::wr32 (uint32_t gpuDwordOff, uint32_t val)
{
  uint32_t byteOff                           = (gpuDwordOff << 2) - mMmioOff;
  *(volatile uint32_t *)(mGmuBase + byteOff) = val;
}

void
Gmu::rmw32 (uint32_t gpuDwordOff, uint32_t mask, uint32_t setBits)
{
  uint32_t v = rd32 (gpuDwordOff);
  wr32 (gpuDwordOff, (v & ~mask) | setBits);
}

bool
Gmu::allocBo (GmuBo &bo, uint64_t iova, uint64_t size, const char *name, bool privileged)
{
  bo.desc = IOBufferMemoryDescriptor::inTaskWithOptions (kernel_task, kIODirectionInOut, size, 4096u);
  if (bo.desc == nullptr) {
    IOLog ("AcQcomAdreno: GMU BO '%s' alloc failed (size=0x%llx)\n", name, (unsigned long long)size);
    return false;
  }

  if (bo.desc->prepare () != kIOReturnSuccess) {
    IOLog ("AcQcomAdreno: GMU BO '%s' prepare failed\n", name);
    freeBo (bo);
    return false;
  }

  bo.virt = reinterpret_cast<uint8_t *> (bo.desc->getBytesNoCopy ());
  bo.iova = iova;
  bo.size = size;
  memset (bo.virt, 0, size);
  CleanInvalidateVa ((uint64_t)(uintptr_t)bo.virt, size);

  if (!mSmmu->mapGmuBuffer (bo.desc, iova, size, false, privileged)) {
    IOLog ("AcQcomAdreno: GMU BO '%s' SMMU map failed at iova=0x%llx\n", name, (unsigned long long)iova);
    freeBo (bo);
    return false;
  }

  return true;
}

void
Gmu::freeBo (GmuBo &bo)
{
  if (bo.desc != nullptr) {
    bo.desc->release ();
    bo.desc = nullptr;
  }
  bo.virt = nullptr;
  bo.iova = 0;
  bo.size = 0;
}

bool
Gmu::init (uint64_t gpuBasePhys, uint64_t gmuPhys, uint64_t gmuSize, uint64_t rsccPhys, uint64_t rsccSize,
           uint64_t pdcPhys, uint64_t pdcSize, GpuSmmu *smmu, const CmdDb *cmdDb)
{
  cleanup ();

  if ((smmu == nullptr) || (cmdDb == nullptr) || (gmuPhys < gpuBasePhys)) {
    return false;
  }

  mSmmu    = smmu;
  mCmdDb   = cmdDb;
  mMmioOff = (uint32_t)(gmuPhys - gpuBasePhys);

  if (!MapMmioRegion (gmuPhys, gmuSize, &mGmuDesc, &mGmuMap, &mGmuBase) ||
      !MapMmioRegion (rsccPhys, rsccSize, &mRsccDesc, &mRsccMap, &mRsccBase) ||
      !MapMmioRegion (pdcPhys, pdcSize, &mPdcDesc, &mPdcMap, &mPdcBase)) {
    IOLog ("AcQcomAdreno: GMU MMIO map failed\n");
    cleanup ();
    return false;
  }

  // Build GX and CX ARC vote tables from cmd-db.
  const uint8_t *gmxcData = nullptr;
  uint32_t       gmxcLen  = 0;
  const char    *gxSecId  = cmdDb->readAuxData ("gmxc.lvl", &gmxcData, &gmxcLen) ? "gmxc.lvl" : "mx.lvl";

  mNrGpuOpp = (uint32_t)(sizeof (kGpuOppFreqKhz) / sizeof (kGpuOppFreqKhz[0]));
  mNrGmuOpp = (uint32_t)(sizeof (kGmuOppFreqKhz) / sizeof (kGmuOppFreqKhz[0]));
  for (uint32_t i = 0; i < mNrGpuOpp; i++) {
    mGpuFreqKhz[i] = kGpuOppFreqKhz[i];
  }
  for (uint32_t i = 0; i < mNrGmuOpp; i++) {
    mGmuFreqKhz[i] = kGmuOppFreqKhz[i];
  }

  if (!cmdDb->buildArcVotes (kGpuOppLevels, mNrGpuOpp, "gfx.lvl", gxSecId, mGxVotes) ||
      !cmdDb->buildArcVotes (kGmuOppLevels, mNrGmuOpp, "cx.lvl", "mx.lvl", mCxVotes)) {
    IOLog ("AcQcomAdreno: GMU ARC vote build failed (gxSec=%s)\n", gxSecId);
    cleanup ();
    return false;
  }

  IOLog ("AcQcomAdreno: GMU votes ready (gxSec=%s, gx[1]=0x%08x, cx[1]=0x%08x)\n", gxSecId, mGxVotes[1], mCxVotes[1]);

  // Fixed-IOVA GMU regions (debug, dummy, icache) require IOMMU_PRIV (AP=0b00)
  // so Cortex-M3 privileged instruction fetches & accesses pass ARMv8 SMMU permission checks.
  if (!allocBo (mDebug, kGmuDebugIova, kGmuDebugSize, "debug", true) ||
      !allocBo (mDummy, kGmuDummyIova, kGmuDummySize, "dummy", true) ||
      !allocBo (mIcache, kGmuIcacheIova, kGmuIcacheSize, "icache", true) ||
      !allocBo (mLog, kGmuLogIova, kGmuLogSize, "log", false) ||
      !allocBo (mHfi, kGmuHfiIova, kGmuHfiSize, "hfi", false)) {
    cleanup ();
    return false;
  }

  initHfiQueues ();
  initRpmh ();
  return true;
}

void
Gmu::initHfiQueues ()
{
  HfiQueueTableHeader *table   = reinterpret_cast<HfiQueueTableHeader *> (mHfi.virt);
  HfiQueueHeader      *headers = reinterpret_cast<HfiQueueHeader *> (mHfi.virt + sizeof (HfiQueueTableHeader));

  table->version      = 0u;
  table->size         = sizeof (HfiQueueTableHeader) + kHfiMaxQueues * sizeof (HfiQueueHeader);
  table->qhdr0Offset  = sizeof (HfiQueueTableHeader) >> 2;
  table->qhdrSize     = sizeof (HfiQueueHeader) >> 2;
  table->numQueues    = kHfiMaxQueues;
  table->activeQueues = kHfiMaxQueues;

  for (uint32_t q = 0; q < kHfiMaxQueues; q++) {
    uint64_t qOff          = (uint64_t)(q + 1u) * 4096ULL;
    headers[q].status      = 1u;
    headers[q].iova        = (uint32_t)(mHfi.iova + qOff);
    headers[q].type        = (10u << 8) | q; // non-legacy IDs: 0=cmd, 1=resp, 2=dbg
    headers[q].size        = 4096u >> 2;
    headers[q].msgSize     = 0u;
    headers[q].dropped     = 0u;
    headers[q].rxWatermark = 1u;
    headers[q].txWatermark = 1u;
    headers[q].rxRequest   = 1u;
    headers[q].txRequest   = 0u;
    headers[q].readIndex   = 0u;
    headers[q].writeIndex  = 0u;
  }

  CleanInvalidateVa ((uint64_t)(uintptr_t)mHfi.virt, mHfi.size);
}

void
Gmu::initRpmh ()
{
  auto wrRscc = [&] (uint32_t dwordOff, uint32_t val) { *(volatile uint32_t *)(mRsccBase + (dwordOff << 2)) = val; };
  auto wrPdc  = [&] (uint32_t dwordOff, uint32_t val) { *(volatile uint32_t *)(mPdcBase + (dwordOff << 2)) = val; };

  // Disable SDE clock gating and configure RSC-PDC handshake (A650/A660/A690 pdc_in_aop=true).
  wrRscc (kRegRsccRscStatus0Drv0, (1u << 24));
  wrRscc (kRegRsccPdcSlaveIdDrv0, 1u);
  wrRscc (kRegRsccHiddenTcsCmd0Data, 0u);
  wrRscc (kRegRsccHiddenTcsCmd0Addr, 0u);
  wrRscc (kRegRsccHiddenTcsCmd0Data + 2u, 0u);
  wrRscc (kRegRsccHiddenTcsCmd0Addr + 2u, 0u);
  wrRscc (kRegRsccHiddenTcsCmd0Data + 4u, 0x80000000u);
  wrRscc (kRegRsccHiddenTcsCmd0Addr + 4u, 0u);
  wrRscc (kRegRsccOverrideStartAddr, 0u);
  wrRscc (kRegRsccPdcSeqStartAddr, 0x4520u);
  wrRscc (kRegRsccPdcMatchValueLo, 0x4510u);
  wrRscc (kRegRsccPdcMatchValueHi, 0x4514u);

  // Load A650/A690 RSC sequencer uCode.
  wrRscc (kRegRsccSeqMem0Drv0 + 0u, 0xEAAAE5A0u);
  wrRscc (kRegRsccSeqMem0Drv0 + 1u, 0xE1A1EBABu);
  wrRscc (kRegRsccSeqMem0Drv0 + 2u, 0xA2E0A581u);
  wrRscc (kRegRsccSeqMem0Drv0 + 3u, 0xECAC82E2u);
  wrRscc (kRegRsccSeqMem0Drv0 + 4u, 0x0020EDADu);

  // Enable GPU PDC (configured by AOP).
  wrPdc (kRegPdcGpuSeqStartAddr, 0u);
  wrPdc (kRegPdcGpuEnablePdc, 0x80000001u);
  __asm__ volatile ("dsb sy" ::: "memory");
}

bool
Gmu::loadFirmware (const uint8_t *fw, uint32_t fwLen)
{
  if ((fw == nullptr) || (fwLen < sizeof (GmuFwBlock))) {
    return false;
  }

  static constexpr uint32_t kItcmBase = 0x00000000u;
  static constexpr uint32_t kDtcmBase = 0x10004000u;
  static constexpr uint32_t kTcmSize  = 0x00004000u;

  uint32_t off        = 0;
  uint32_t loadedBlks = 0;
  while ((off + sizeof (GmuFwBlock)) <= fwLen) {
    const GmuFwBlock *blk = reinterpret_cast<const GmuFwBlock *> (fw + off);
    if (((uint64_t)off + sizeof (GmuFwBlock) + blk->size) > fwLen) {
      IOLog ("AcQcomAdreno: GMU fw truncated block at off=0x%x\n", off);
      return false;
    }

    if (blk->size > 0u) {
      if ((blk->addr >= kItcmBase) && ((blk->addr + blk->size) <= (kItcmBase + kTcmSize))) {
        uint32_t regBase = kRegGmuCm3ItcmStart + ((blk->addr - kItcmBase) >> 2);
        uint32_t dwords  = blk->size >> 2;
        for (uint32_t i = 0; i < dwords; i++) {
          wr32 (regBase + i, blk->data[i]);
        }
        loadedBlks++;
      } else if ((blk->addr >= kDtcmBase) && ((blk->addr + blk->size) <= (kDtcmBase + kTcmSize))) {
        uint32_t regBase = kRegGmuCm3DtcmStart + ((blk->addr - kDtcmBase) >> 2);
        uint32_t dwords  = blk->size >> 2;
        for (uint32_t i = 0; i < dwords; i++) {
          wr32 (regBase + i, blk->data[i]);
        }
        loadedBlks++;
      } else if (CopyFwBlockToBo (mIcache, blk) || CopyFwBlockToBo (mDummy, blk) || CopyFwBlockToBo (mDebug, blk)) {
        loadedBlks++;
      } else {
        IOLog ("AcQcomAdreno: GMU fw unmatched block addr=0x%08x size=0x%x\n", blk->addr, blk->size);
      }
    }

    off += (uint32_t)sizeof (GmuFwBlock) + blk->size;
  }

  __asm__ volatile ("dsb sy" ::: "memory");
  uint32_t ver = rd32 (kRegGmuCoreFwVersion);
  IOLog ("AcQcomAdreno: loaded GMU fw (%u blocks, rawVer=0x%08x -> v%u.%u.%u)\n", loadedBlks, ver, (ver >> 28) & 0xFu,
         (ver >> 16) & 0xFFFu, ver & 0xFFFFu);
  return loadedBlks > 0u;
}

bool
Gmu::bootAndStartHfi (const uint8_t *gmuFw, uint32_t gmuFwLen, volatile uint8_t *gpuMmio)
{
  if ((mGmuBase == nullptr) || (gpuMmio == nullptr)) {
    return false;
  }

  // Clear and mask GMU host interrupts during polled bringup.
  wr32 (kRegGmuAoHostIntrClr, 0xFFFFFFFFu);
  wr32 (kRegGmuAoHostIntrMask, 0xFFFFFFFFu);
  wr32 (kRegGmu2HostIntrClr, 0xFFFFFFFFu);
  wr32 (kRegGmu2HostIntrMask, 0xFFFFFFFFu);

  // Vote veto for FAL10 and enable TCM retention.
  wr32 (kRegGmuCxFalnextIntf, 1u);
  wr32 (kRegGmuCxFalIntf, 1u);
  wr32 (kRegGmuGeneral7, 1u);

  if (!loadFirmware (gmuFw, gmuFwLen)) {
    return false;
  }

  wr32 (kRegGmuCm3FwInitResult, 0u);
  wr32 (kRegGmuCm3BootConfig, 0x02u);

  wr32 (kRegGmuHfiQtblAddr, (uint32_t)mHfi.iova);
  wr32 (kRegGmuHfiQtblInfo, 1u);

  // AHB fence range for A6xx: upper=0xa, lower=0xa0.
  wr32 (kRegGmuAhbFenceRange0, (1u << 31) | (0xAu << 18) | 0xA0u);
  wr32 (kRegGmuCm3Cfg, 0x4052u);

  // Adreno 690 chip_id = 0x06090000.
  wr32 (kRegGmuHfiSfrAddr, 0x06090000u);
  wr32 (kRegGmuCxPwrColCpMsg, (uint32_t)mLog.iova | ((uint32_t)(mLog.size / 4096u) - 1u));

  // GBIF CX QSB configuration before GMU wakeup (a640_gbif).
  *(volatile uint32_t *)(gpuMmio + (kRegGbifQsbSide0 << 2)) = 0x00071620u;
  *(volatile uint32_t *)(gpuMmio + (kRegGbifQsbSide1 << 2)) = 0x00071620u;
  *(volatile uint32_t *)(gpuMmio + (kRegGbifQsbSide2 << 2)) = 0x00071620u;
  *(volatile uint32_t *)(gpuMmio + (kRegGbifQsbSide3 << 2)) = 0x00071620u;

  // Power config: keep GMU in ACTIVE mode (no IFPC collapse yet) and enable RPMh voting.
  wr32 (kRegGmuSysBusConfig, 1u);
  wr32 (kRegGmuIcacheConfig, 1u);
  wr32 (kRegGmuDcacheConfig, 1u);
  wr32 (kRegGmuPwrColInterFrameCtrl, 0x09C40400u);
  rmw32 (kRegGmuRpmhCtrl, 0u, (1u << 0) | (1u << 4) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11));

  // Start GMU Cortex-M3 core.
  uint32_t fwVer    = rd32 (kRegGmuCm3DtcmStart + 0xFF8u);
  uint32_t mask     = (fwVer <= 0x20010004u) ? 0xFFFFFFFFu : 0x1FFu;
  uint32_t expected = (fwVer <= 0x20010004u) ? 0xBABEFACEu : 0x100u;

  wr32 (kRegGmuCm3Sysreset, 1u);
  wr32 (kRegGmuCxPwrColCpResp, 0u);
  __asm__ volatile ("dsb sy" ::: "memory");
  wr32 (kRegGmuCm3Sysreset, 0u);
  __asm__ volatile ("dsb sy" ::: "memory");

  bool     booted  = false;
  uint32_t initRes = 0;
  for (uint32_t i = 0; i < 2000u; i++) {
    initRes = rd32 (kRegGmuCm3FwInitResult);
    if ((initRes & mask) == expected) {
      booted = true;
      break;
    }
    IODelay (100);
  }

  if (!booted) {
    IOLog ("AcQcomAdreno: GMU CM3 boot timeout (initResult=0x%08x expected=0x%08x mask=0x%08x)\n", initRes, expected,
           mask);
    dumpState ("cm3_timeout");
    mSmmu->dumpFaults ("cm3_timeout");
    return false;
  }

  IOLog ("AcQcomAdreno: GMU CM3 booted (initResult=0x%08x)\n", initRes);

  // Start HFI queues.
  wr32 (kRegGmuHfiCtrlInit, 1u);
  __asm__ volatile ("dsb sy" ::: "memory");
  bool hfiReady = false;
  for (uint32_t i = 0; i < 500u; i++) {
    if ((rd32 (kRegGmuHfiCtrlStatus) & 1u) != 0u) {
      hfiReady = true;
      break;
    }
    IODelay (100);
  }

  if (!hfiReady) {
    IOLog ("AcQcomAdreno: GMU HFI init timeout (status=0x%08x)\n", rd32 (kRegGmuHfiCtrlStatus));
    dumpState ("hfi_init_timeout");
    return false;
  }

  // Non-legacy HFI handshake sequence.
  if (!hfiSendPerfTable () || !hfiSendBwTable () || !hfiSendCoreFwStart () || !hfiSendStart ()) {
    IOLog ("AcQcomAdreno: GMU HFI handshake failed\n");
    dumpState ("hfi_handshake_fail");
    mSmmu->dumpFaults ("hfi_handshake_fail");
    return false;
  }

  // Vote GPU OPP index 1 (270 MHz LOW_SVS) first to bring up GX rail safely,
  // then step up to NOM (606 MHz, OPP 5) + active LPDDR5 bandwidth (BW level 1).
  if (!hfiSetFreq (1u, 0u)) {
    IOLog ("AcQcomAdreno: GMU initial GX freq vote failed\n");
    dumpState ("hfi_freq_fail");
    return false;
  }

  uint32_t activeMhz = 270u;
  uint32_t activeBw  = 0u;
  if (hfiSetFreq (8u, 1u)) {
    activeMhz = 690u;
    activeBw  = 1u;
  } else if (hfiSetFreq (7u, 1u)) {
    activeMhz = 655u;
    activeBw  = 1u;
  } else if (hfiSetFreq (5u, 1u)) {
    activeMhz = 606u;
    activeBw  = 1u;
  } else if (hfiSetFreq (4u, 0u)) {
    activeMhz = 547u;
  } else if (hfiSetFreq (2u, 0u)) {
    activeMhz = 410u;
  }

  IOLog ("AcQcomAdreno: GMU HFI started and GX freq voted (%u MHz, bw=%u, gxIsOn=%u)\n", activeMhz, activeBw,
         gxIsOn () ? 1u : 0u);
  return true;
}

bool
Gmu::hfiSendMsg (uint32_t msgId, void *msg, uint32_t msgBytes)
{
  HfiQueueHeader *headers = reinterpret_cast<HfiQueueHeader *> (mHfi.virt + sizeof (HfiQueueTableHeader));
  HfiQueueHeader *cmdHdr  = &headers[kHfiCmdQueue];
  HfiQueueHeader *respHdr = &headers[kHfiRespQueue];
  uint32_t       *cmdBuf  = reinterpret_cast<uint32_t *> (mHfi.virt + 4096u);
  uint32_t       *respBuf = reinterpret_cast<uint32_t *> (mHfi.virt + 8192u);

  uint32_t dwords = msgBytes >> 2;
  uint32_t seq    = (++mHfiSeq) & 0xFFFu;
  if (seq == 0u) {
    seq = (++mHfiSeq) & 0xFFFu;
  }

  uint32_t *words = reinterpret_cast<uint32_t *> (msg);
  words[0]        = (seq << 20) | (kHfiMsgCmd << 16) | ((dwords & 0xFFu) << 8) | (msgId & 0xFFu);

  CleanInvalidateVa ((uint64_t)(uintptr_t)cmdHdr, sizeof (HfiQueueHeader));
  uint32_t idx = cmdHdr->writeIndex;
  for (uint32_t i = 0; i < dwords; i++) {
    cmdBuf[idx] = words[i];
    idx         = (idx + 1u) % cmdHdr->size;
  }
  while ((idx & 3u) != 0u) {
    cmdBuf[idx] = 0xFAFAFAFAu;
    idx         = (idx + 1u) % cmdHdr->size;
  }

  CleanVa ((uint64_t)(uintptr_t)cmdBuf, 4096u);
  __asm__ volatile ("dsb sy" ::: "memory");
  cmdHdr->writeIndex = idx;
  CleanVa ((uint64_t)(uintptr_t)cmdHdr, sizeof (HfiQueueHeader));
  __asm__ volatile ("dsb sy" ::: "memory");

  wr32 (kRegHost2GmuIntrSet, 0x01u);

  // Poll for response interrupt and drain response queue.
  for (uint32_t waitPass = 0; waitPass < 10000u; waitPass++) {
    uint32_t intr = rd32 (kRegGmu2HostIntrInfo);
    if ((intr & kGmuIntrCm3Fault) != 0u) {
      IOLog ("AcQcomAdreno: GMU CM3_FAULT while waiting for HFI msg %u (intr=0x%08x)\n", msgId, intr);
      wr32 (kRegGmu2HostIntrClr, intr);
      return false;
    }

    if ((intr & kGmuIntrMsgq) != 0u) {
      wr32 (kRegGmu2HostIntrClr, kGmuIntrMsgq);
    }

    CleanInvalidateVa ((uint64_t)(uintptr_t)respHdr, sizeof (HfiQueueHeader));
    if (respHdr->readIndex != respHdr->writeIndex) {
      CleanInvalidateVa ((uint64_t)(uintptr_t)respBuf, 4096u);
      uint32_t       rIdx = respHdr->readIndex;
      uint32_t       hdr0 = respBuf[rIdx];
      uint32_t       rId  = hdr0 & 0xFFu;
      uint32_t       rDw  = (hdr0 >> 8) & 0xFFu;
      HfiMsgResponse resp = {};
      uint32_t      *dst  = reinterpret_cast<uint32_t *> (&resp);
      uint32_t       maxD = (uint32_t)(sizeof (resp) >> 2);
      for (uint32_t i = 0; i < rDw; i++) {
        uint32_t w = respBuf[rIdx];
        if (i < maxD) {
          dst[i] = w;
        }
        rIdx = (rIdx + 1u) % respHdr->size;
      }
      rIdx = ((rIdx + 3u) & ~3u) % respHdr->size;
      __asm__ volatile ("dsb sy" ::: "memory");
      respHdr->readIndex = rIdx;
      CleanVa ((uint64_t)(uintptr_t)respHdr, sizeof (HfiQueueHeader));

      if (rId == kHfiF2hMsgError) {
        IOLog ("AcQcomAdreno: GMU HFI F2H error code=%u\n", resp.retHeader);
        continue;
      }

      uint32_t ackSeq = (resp.retHeader >> 20) & 0xFFFu;
      if (ackSeq != seq) {
        continue;
      }

      if (resp.error != 0u) {
        IOLog ("AcQcomAdreno: GMU HFI msg %u seq=%u returned error=%u\n", msgId, seq, resp.error);
        return false;
      }
      return true;
    }

    IODelay (100);
  }

  IOLog ("AcQcomAdreno: GMU HFI msg %u seq=%u timed out (intr=0x%08x)\n", msgId, seq, rd32 (kRegGmu2HostIntrInfo));
  return false;
}

bool
Gmu::hfiSendPerfTable ()
{
  HfiMsgPerfTable msg = {};
  msg.numGpuLevels    = mNrGpuOpp;
  msg.numGmuLevels    = mNrGmuOpp;

  for (uint32_t i = 0; i < mNrGpuOpp; i++) {
    msg.gxVotes[i].vote = mGxVotes[i];
    msg.gxVotes[i].acd  = 0xFFFFFFFFu;
    msg.gxVotes[i].freq = mGpuFreqKhz[i];
  }
  for (uint32_t i = 0; i < mNrGmuOpp; i++) {
    msg.cxVotes[i].vote = mCxVotes[i];
    msg.cxVotes[i].freq = mGmuFreqKhz[i];
  }

  return hfiSendMsg (kHfiH2fMsgPerfTbl, &msg, sizeof (msg));
}

bool
Gmu::hfiSendBwTable ()
{
  // A690 BW table: level 0 = idle floor, level 1 = high-bandwidth LPDDR5 active vote.
  HfiMsgBwTable msg  = {};
  msg.bwLevelNum     = 2u;
  msg.ddrCmdsNum     = 3u;
  msg.ddrWaitBitmask = 0x01u;

  uint32_t sh0 = mCmdDb->readAddr ("SH0");
  uint32_t mc0 = mCmdDb->readAddr ("MC0");
  uint32_t acv = mCmdDb->readAddr ("ACV");
  uint32_t cn0 = mCmdDb->readAddr ("CN0");

  msg.ddrCmdsAddrs[0] = (sh0 != 0u) ? sh0 : 0x50004u;
  msg.ddrCmdsAddrs[1] = (mc0 != 0u) ? mc0 : 0x50000u;
  msg.ddrCmdsAddrs[2] = (acv != 0u) ? acv : 0x500ACu;
  // Level 0: idle floor (BCM commit=1, valid=0, vote=0)
  msg.ddrCmdsData[0][0] = 0x40000000u;
  msg.ddrCmdsData[0][1] = 0x40000000u;
  msg.ddrCmdsData[0][2] = 0x40000000u;
  // Level 1: active high-BW LPDDR5 vote (BCM commit=1, valid=1, x=high)
  msg.ddrCmdsData[1][0] = 0x600003FFu;
  msg.ddrCmdsData[1][1] = 0x600003FFu;
  msg.ddrCmdsData[1][2] = 0x60000008u;

  msg.cnocCmdsNum        = 1u;
  msg.cnocWaitBitmask    = 0x01u;
  msg.cnocCmdsAddrs[0]   = (cn0 != 0u) ? cn0 : 0x5003Cu;
  msg.cnocCmdsData[0][0] = 0x40000000u;
  msg.cnocCmdsData[1][0] = 0x60000001u;

  IOLog ("AcQcomAdreno: HFI BW addrs sh0=0x%x mc0=0x%x acv=0x%x cn0=0x%x\n", msg.ddrCmdsAddrs[0], msg.ddrCmdsAddrs[1],
         msg.ddrCmdsAddrs[2], msg.cnocCmdsAddrs[0]);
  return hfiSendMsg (kHfiH2fMsgBwTable, &msg, sizeof (msg));
}

bool
Gmu::hfiSendCoreFwStart ()
{
  HfiMsgCoreFwStart msg = {};
  return hfiSendMsg (kHfiH2fMsgCoreFw, &msg, sizeof (msg));
}

bool
Gmu::hfiSendStart ()
{
  HfiMsgStart msg = {};
  return hfiSendMsg (kHfiH2fMsgStart, &msg, sizeof (msg));
}

bool
Gmu::hfiSetFreq (uint32_t freqIdx, uint32_t bwIdx)
{
  HfiMsgGxBwPerfVote msg = {};
  msg.ackType            = 1u;
  msg.freq               = freqIdx;
  msg.bw                 = bwIdx;
  return hfiSendMsg (kHfiH2fMsgPerfVote, &msg, sizeof (msg));
}

bool
Gmu::setOobGpu ()
{
  wr32 (kRegHost2GmuIntrSet, kGmuOobGpuSetBit);
  __asm__ volatile ("dsb sy" ::: "memory");

  for (uint32_t i = 0; i < 1000u; i++) {
    uint32_t v = rd32 (kRegGmu2HostIntrInfo);
    if ((v & kGmuOobGpuAckBit) != 0u) {
      wr32 (kRegGmu2HostIntrClr, kGmuOobGpuAckBit);
      return true;
    }
    IODelay (100);
  }

  IOLog ("AcQcomAdreno: GMU OOB_GPU_SET timeout (intr=0x%08x)\n", rd32 (kRegGmu2HostIntrInfo));
  return false;
}

void
Gmu::clearOobGpu ()
{
  wr32 (kRegHost2GmuIntrSet, kGmuOobGpuClrBit);
  __asm__ volatile ("dsb sy" ::: "memory");
}

bool
Gmu::gxIsOn () const
{
  uint32_t v = rd32 (kRegGmuSptpracPwrClkStatus);
  return (v & ((1u << 6) | (1u << 7))) == 0u;
}

bool
Gmu::isIdle () const
{
  return (rd32 (kRegGmuAoGpuCxBusyStatus) & (1u << 23)) == 0u;
}

void
Gmu::dumpState (const char *tag) const
{
  if (mGmuBase == nullptr) {
    return;
  }
  IOLog ("AcQcomAdreno: GMU[%s] fwInit=0x%08x pwrClk=0x%08x rpmhState=0x%08x intr=0x%08x aoIntr=0x%08x fence=0x%08x\n",
         tag, rd32 (kRegGmuCm3FwInitResult), rd32 (kRegGmuSptpracPwrClkStatus), rd32 (kRegGmuCxRpmhPowerState),
         rd32 (kRegGmu2HostIntrInfo), rd32 (kRegGmuAoHostIntrStatus), rd32 (kRegGmuAhbFenceStatus));
}

void
Gmu::cleanup ()
{
  freeBo (mHfi);
  freeBo (mLog);
  freeBo (mIcache);
  freeBo (mDummy);
  freeBo (mDebug);

  mGmuBase  = nullptr;
  mRsccBase = nullptr;
  mPdcBase  = nullptr;

  if (mPdcMap != nullptr) {
    mPdcMap->release ();
    mPdcMap = nullptr;
  }
  if (mPdcDesc != nullptr) {
    mPdcDesc->release ();
    mPdcDesc = nullptr;
  }
  if (mRsccMap != nullptr) {
    mRsccMap->release ();
    mRsccMap = nullptr;
  }
  if (mRsccDesc != nullptr) {
    mRsccDesc->release ();
    mRsccDesc = nullptr;
  }
  if (mGmuMap != nullptr) {
    mGmuMap->release ();
    mGmuMap = nullptr;
  }
  if (mGmuDesc != nullptr) {
    mGmuDesc->release ();
    mGmuDesc = nullptr;
  }
}

} // namespace Adreno
