/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * Based on Linux drivers/clk/qcom/gpucc-sc8280xp.c:
 *   Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 *   Copyright (c) 2022, Linaro Limited
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "AdrenoRegs.h"

namespace Adreno {

namespace {

static constexpr uint32_t kGdscSwCollapse = (1u << 0);
static constexpr uint32_t kGdscHwCtrl     = (1u << 1);
static constexpr uint32_t kGdscPwrOn      = (1u << 31);
static constexpr uint32_t kCbcrClkEnable  = (1u << 0);
static constexpr uint32_t kCbcrHwCtl      = (1u << 1);
static constexpr uint32_t kCbcrClkOff     = (1u << 31);
static constexpr uint32_t kRcgCmdUpdate   = (1u << 0);

// SC8280XP GPUCC offsets (from 0x03d90000)
static constexpr uint32_t kGpuccPll0Base      = 0x0000u;
static constexpr uint32_t kGpuccPll1Base      = 0x0100u;
static constexpr uint32_t kGpuccCxoAonCbcr    = 0x1004u;
static constexpr uint32_t kGpuccCxGdscr       = 0x106Cu;
static constexpr uint32_t kGpuccCxGdscHwCtrl  = 0x1540u;
static constexpr uint32_t kGpuccAhbCbcr       = 0x1078u;
static constexpr uint32_t kGpuccCrcAhbCbcr    = 0x107Cu;
static constexpr uint32_t kGpuccCxSnocDvmCbcr = 0x108Cu;
static constexpr uint32_t kGpuccSleepCbcr     = 0x1090u;
static constexpr uint32_t kGpuccCxGmuCbcr     = 0x1098u;
static constexpr uint32_t kGpuccCxoCbcr       = 0x109Cu;
static constexpr uint32_t kGpuccGmuCmdRcgr    = 0x1120u;
static constexpr uint32_t kGpuccCbCbcr        = 0x1170u;
static constexpr uint32_t kGpuccHubAonCbcr    = 0x1178u;
static constexpr uint32_t kGpuccHubCmdRcgr    = 0x117Cu;
static constexpr uint32_t kGpuccHubCxIntCbcr  = 0x1204u;
static constexpr uint32_t kGpuccHlos1SmmuCbcr = 0x5000u;

// Lucid 5LPE (TRION-compatible) Alpha PLL register offsets
static constexpr uint32_t kPllLVal       = 0x04u;
static constexpr uint32_t kPllUserCtl    = 0x0Cu;
static constexpr uint32_t kPllUserCtlU   = 0x10u;
static constexpr uint32_t kPllUserCtlU1  = 0x14u;
static constexpr uint32_t kPllConfigCtl  = 0x18u;
static constexpr uint32_t kPllConfigCtlU = 0x1Cu;
static constexpr uint32_t kPllConfigCtl1 = 0x20u;
static constexpr uint32_t kPllTestCtl    = 0x24u;
static constexpr uint32_t kPllTestCtlU   = 0x28u;
static constexpr uint32_t kPllTestCtlU1  = 0x2Cu;
static constexpr uint32_t kPllOpmode     = 0x38u;
static constexpr uint32_t kPllAlphaVal   = 0x40u;

} // namespace

bool
Gpucc::init (uint64_t physAddr, uint64_t size)
{
  cleanup ();

  if ((physAddr == 0ULL) || (size < 0x6000u)) {
    return false;
  }

  mDesc = IOMemoryDescriptor::withPhysicalAddress (physAddr, size, kIODirectionInOut);
  if (mDesc == nullptr) {
    return false;
  }

  mMap = mDesc->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
  if (mMap == nullptr) {
    cleanup ();
    return false;
  }

  mBase = reinterpret_cast<volatile uint8_t *> (mMap->getVirtualAddress ());
  mSize = size;

  uint32_t probe = rd32 (kGpuccCxGdscr);
  if (probe == 0xFFFFFFFFu) {
    IOLog ("AcQcomAdreno: gpucc probe returned 0xFFFFFFFF (no hardware?)\n");
    cleanup ();
    return false;
  }

  IOLog ("AcQcomAdreno: gpucc mapped at 0x%llx (cx_gdscr=0x%08x)\n", (unsigned long long)physAddr, probe);
  return true;
}

void
Gpucc::cleanup ()
{
  mBase = nullptr;
  mSize = 0;
  if (mMap != nullptr) {
    mMap->release ();
    mMap = nullptr;
  }
  if (mDesc != nullptr) {
    mDesc->release ();
    mDesc = nullptr;
  }
}

bool
Gpucc::enableGdsc (uint32_t reg)
{
  uint32_t v = rd32 (reg);
  if ((v & kGdscPwrOn) != 0u) {
    return true;
  }

  wr32 (reg, v & ~kGdscSwCollapse);
  __asm__ volatile ("dsb sy" ::: "memory");

  for (uint32_t i = 0; i < 10000u; i++) {
    uint32_t cur = rd32 (reg);
    if ((cur & kGdscPwrOn) != 0u) {
      return true;
    }
    if ((cur & kGdscHwCtrl) != 0u) {
      if ((rd32 (kGpuccCxGdscHwCtrl) & kGdscPwrOn) != 0u) {
        return true;
      }
    }
    IODelay (10);
  }

  IOLog ("AcQcomAdreno: gpucc GDSC 0x%x timeout (val=0x%08x, hw_ctrl=0x%08x)\n", reg, rd32 (reg),
         rd32 (kGpuccCxGdscHwCtrl));
  return false;
}

void
Gpucc::configureLucidPll (uint32_t baseOff, uint32_t lVal, uint32_t alphaVal)
{
  if ((rd32 (baseOff + kPllOpmode) & 1u) != 0u) {
    return;
  }

  wr32 (baseOff + kPllLVal, lVal);
  wr32 (baseOff + kPllAlphaVal, alphaVal);
  wr32 (baseOff + kPllConfigCtl, 0x20485699u);
  wr32 (baseOff + kPllConfigCtlU, 0x00002261u);
  wr32 (baseOff + kPllConfigCtl1, 0x2A9A699Cu);
  wr32 (baseOff + kPllTestCtl, 0x00000000u);
  wr32 (baseOff + kPllTestCtlU, 0x00000000u);
  wr32 (baseOff + kPllTestCtlU1, 0x01800000u);
  wr32 (baseOff + kPllUserCtl, 0x00000000u);
  wr32 (baseOff + kPllUserCtlU, 0x00000805u);
  wr32 (baseOff + kPllUserCtlU1, 0x00000000u);
  __asm__ volatile ("dsb sy" ::: "memory");
}

bool
Gpucc::setRcg (uint32_t cmdReg, uint32_t srcSel, uint32_t hidDiv)
{
  uint32_t cfgReg = cmdReg + 4u;
  uint32_t cfg    = rd32 (cfgReg);
  cfg &= ~((0x7u << 8) | 0x1Fu);
  cfg |= ((srcSel & 0x7u) << 8) | (hidDiv & 0x1Fu);
  wr32 (cfgReg, cfg);
  __asm__ volatile ("dsb sy" ::: "memory");

  wr32 (cmdReg, rd32 (cmdReg) | kRcgCmdUpdate);
  __asm__ volatile ("dsb sy" ::: "memory");

  for (uint32_t i = 0; i < 5000u; i++) {
    if ((rd32 (cmdReg) & kRcgCmdUpdate) == 0u) {
      return true;
    }
    IODelay (5);
  }

  IOLog ("AcQcomAdreno: gpucc RCG 0x%x update timeout (cmd=0x%08x cfg=0x%08x)\n", cmdReg, rd32 (cmdReg), rd32 (cfgReg));
  return false;
}

bool
Gpucc::enableCbcr (uint32_t reg, bool delayOnly)
{
  uint32_t v = rd32 (reg);
  if (((v & kCbcrClkEnable) != 0u) && (((v & kCbcrClkOff) == 0u) || ((v & kCbcrHwCtl) != 0u) || delayOnly)) {
    return true;
  }

  wr32 (reg, v | kCbcrClkEnable);
  __asm__ volatile ("dsb sy" ::: "memory");

  if (delayOnly || ((rd32 (reg) & kCbcrHwCtl) != 0u)) {
    IODelay (10);
    return true;
  }

  for (uint32_t i = 0; i < 5000u; i++) {
    if ((rd32 (reg) & kCbcrClkOff) == 0u) {
      return true;
    }
    IODelay (5);
  }

  IOLog ("AcQcomAdreno: gpucc CBCR 0x%x still off (val=0x%08x)\n", reg, rd32 (reg));
  return false;
}

bool
Gpucc::enableClocks ()
{
  if (mBase == nullptr) {
    return false;
  }

  // Configure GPUCC Lucid 5LPE PLLs (GMU firmware activates them when scaling).
  configureLucidPll (kGpuccPll0Base, 0x1Cu, 0xA555u);
  configureLucidPll (kGpuccPll1Base, 0x1Au, 0x0AAAu);

  // Critical CBCRs kept on during probe in gpucc-sc8280xp.
  enableCbcr (kGpuccCbCbcr, true);
  enableCbcr (kGpuccCxoAonCbcr, false);

  // Power up CX GDSC before enabling CX-domain branches (including GPU_CC_CXO_CLK).
  if (!enableGdsc (kGpuccCxGdscr)) {
    return false;
  }

  // Program GMU RCG = 200 MHz (GPLL0_DIV=300MHz, src=6, div=1.5 -> hid=2)
  // and HUB RCG = 200 MHz (GPLL0=600MHz, src=5, div=3.0 -> hid=5).
  bool ok = true;
  ok &= setRcg (kGpuccGmuCmdRcgr, 6u, 2u);
  ok &= setRcg (kGpuccHubCmdRcgr, 5u, 5u);

  ok &= enableCbcr (kGpuccCxoCbcr, false);
  ok &= enableCbcr (kGpuccAhbCbcr, true);
  ok &= enableCbcr (kGpuccCrcAhbCbcr, false);
  ok &= enableCbcr (kGpuccCxSnocDvmCbcr, false);
  ok &= enableCbcr (kGpuccSleepCbcr, false);
  ok &= enableCbcr (kGpuccCxGmuCbcr, false);
  ok &= enableCbcr (kGpuccHubAonCbcr, false);
  ok &= enableCbcr (kGpuccHubCxIntCbcr, false);
  ok &= enableCbcr (kGpuccHlos1SmmuCbcr, false);

  IOLog ("AcQcomAdreno: gpucc clocks enabled (ok=%u, cx_gdscr=0x%08x, cx_gmu=0x%08x, smmu_vote=0x%08x)\n", ok ? 1u : 0u,
         rd32 (kGpuccCxGdscr), rd32 (kGpuccCxGmuCbcr), rd32 (kGpuccHlos1SmmuCbcr));
  return ok;
}

} // namespace Adreno
