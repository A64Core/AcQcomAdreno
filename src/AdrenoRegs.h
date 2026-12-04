/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * Based on Linux drivers/gpu/drm/msm/adreno/a6xx_gpu.c and adreno register definitions:
 *   Copyright (c) 2017-2021, The Linux Foundation. All rights reserved.
 *   Copyright (c) 2022, Qualcomm Innovation Center, Inc. All rights reserved.
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef AC_QCOM_ADRENO_REGS_H_
#define AC_QCOM_ADRENO_REGS_H_

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <stdint.h>

namespace Adreno {

inline void
CleanInvalidateVa (uint64_t va, uint64_t len)
{
  if ((va == 0ULL) || (len == 0ULL)) {
    return;
  }

  uint64_t start = va & ~63ULL;
  uint64_t end   = (va + len + 63ULL) & ~63ULL;
  for (uint64_t p = start; p < end; p += 64ULL) {
    __asm__ volatile ("dc civac, %0" : : "r"(p) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

inline void
CleanVa (uint64_t va, uint64_t len)
{
  if ((va == 0ULL) || (len == 0ULL)) {
    return;
  }

  uint64_t start = va & ~63ULL;
  uint64_t end   = (va + len + 63ULL) & ~63ULL;
  for (uint64_t p = start; p < end; p += 64ULL) {
    __asm__ volatile ("dc cvac, %0" : : "r"(p) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// ============================================================================
// Adreno A6xx / A690 GPU Register Dword Offsets (from GPU MMIO base)
// ============================================================================

static constexpr uint32_t kRegRbbmGbifClientQosCntl   = 0x00011u;
static constexpr uint32_t kRegRbbmGbifHalt            = 0x00016u;
static constexpr uint32_t kRegRbbmGbifHaltAck         = 0x00017u;
static constexpr uint32_t kRegRbbmInterfaceHangIntCtl = 0x0001Fu;
static constexpr uint32_t kRegRbbmIntClearCmd         = 0x00037u;
static constexpr uint32_t kRegRbbmInt0Mask            = 0x00038u;
static constexpr uint32_t kRegRbbmSpHystCnt           = 0x00042u;
static constexpr uint32_t kRegRbbmSwResetCmd          = 0x00043u;
static constexpr uint32_t kRegRbbmRacThresholdCnt     = 0x00044u;
static constexpr uint32_t kRegRbbmClockCntl           = 0x000AEu;
static constexpr uint32_t kRegRbbmInt0Status          = 0x00201u;
static constexpr uint32_t kRegRbbmStatus              = 0x00210u;
static constexpr uint32_t kRegRbbmStatus3             = 0x00213u;
static constexpr uint32_t kRegRbbmPerfctrCntl         = 0x00500u;
static constexpr uint32_t kRegRbbmPerfctrGpuBusyMask  = 0x0050Bu;
static constexpr uint32_t kRegRbbmIsdbCnt             = 0x00533u;
static constexpr uint32_t kRegRbbmNcModeCntl          = 0x00534u;

static constexpr uint32_t kRegCpRbBase           = 0x00800u;
static constexpr uint32_t kRegCpRbCntl           = 0x00802u;
static constexpr uint32_t kRegCpRbRptrAddr       = 0x00804u;
static constexpr uint32_t kRegCpRbRptr           = 0x00806u;
static constexpr uint32_t kRegCpRbWptr           = 0x00807u;
static constexpr uint32_t kRegCpSqeCntl          = 0x00808u;
static constexpr uint32_t kRegCpHwFault          = 0x00821u;
static constexpr uint32_t kRegCpInterruptStatus  = 0x00823u;
static constexpr uint32_t kRegCpProtectStatus    = 0x00824u;
static constexpr uint32_t kRegCpSqeInstrBase     = 0x00830u;
static constexpr uint32_t kRegCpChickenDbg       = 0x00841u;
static constexpr uint32_t kRegCpAddrModeCntl     = 0x00842u;
static constexpr uint32_t kRegCpAprivCntl        = 0x00844u;
static constexpr uint32_t kRegCpProtectCntl      = 0x0084Fu;
static constexpr uint32_t kRegCpProtectBase      = 0x00850u;
static constexpr uint32_t kRegCpScratchBase      = 0x00883u;
static constexpr uint32_t kRegCpRoqThresholds1   = 0x008C1u;
static constexpr uint32_t kRegCpRoqThresholds2   = 0x008C2u;
static constexpr uint32_t kRegCpMemPoolSize      = 0x008C3u;
static constexpr uint32_t kRegCpPerfctrCpSel0    = 0x008D0u;
static constexpr uint32_t kRegCpSqeStatAddr      = 0x00908u;
static constexpr uint32_t kRegCpSqeStatData      = 0x00909u;
static constexpr uint32_t kRegCpAhbCntl          = 0x0098Du;
static constexpr uint32_t kRegCpLpacProgFifoSize = 0x00B34u;

static constexpr uint32_t kRegVscAddrModeCntl   = 0x00C01u;
static constexpr uint32_t kRegUcheAddrModeCntl  = 0x00E00u;
static constexpr uint32_t kRegUcheModeCntl      = 0x00E01u;
static constexpr uint32_t kRegUcheCacheWays     = 0x00E17u;
static constexpr uint32_t kRegUcheWriteRangeMax = 0x00E05u;
static constexpr uint32_t kRegUcheWriteThruBase = 0x00E07u;
static constexpr uint32_t kRegUcheTrapBase      = 0x00E09u;
static constexpr uint32_t kRegUcheGmemRangeMin  = 0x00E0Bu;
static constexpr uint32_t kRegUcheGmemRangeMax  = 0x00E0Du;
static constexpr uint32_t kRegUcheClientPf      = 0x00E19u;
static constexpr uint32_t kRegUcheFilterCntl    = 0x00E18u;
static constexpr uint32_t kRegUcheCmdqConfig    = 0x00E3Cu;

static constexpr uint32_t kRegGbifQsbSide0 = 0x03C03u;
static constexpr uint32_t kRegGbifQsbSide1 = 0x03C04u;
static constexpr uint32_t kRegGbifQsbSide2 = 0x03C05u;
static constexpr uint32_t kRegGbifQsbSide3 = 0x03C06u;
static constexpr uint32_t kRegGbifHalt     = 0x03C45u;
static constexpr uint32_t kRegGbifHaltAck  = 0x03C46u;

static constexpr uint32_t kRegGrasA2dBltCntl         = 0x08400u;
static constexpr uint32_t kRegGrasA2dSrcXmin         = 0x08401u;
static constexpr uint32_t kRegGrasA2dSrcXmax         = 0x08402u;
static constexpr uint32_t kRegGrasA2dSrcYmin         = 0x08403u;
static constexpr uint32_t kRegGrasA2dSrcYmax         = 0x08404u;
static constexpr uint32_t kRegGrasA2dDestTl          = 0x08405u;
static constexpr uint32_t kRegGrasA2dDestBr          = 0x08406u;
static constexpr uint32_t kRegGrasAddrModeCntl       = 0x08601u;
static constexpr uint32_t kRegRbA2dBltCntl           = 0x08C00u;
static constexpr uint32_t kRegRbA2dPixelCntl         = 0x08C01u;
static constexpr uint32_t kRegRbA2dDestBufInfo       = 0x08C17u;
static constexpr uint32_t kRegRbA2dDestBufBase       = 0x08C18u;
static constexpr uint32_t kRegRbA2dDestBufPitch      = 0x08C1Au;
static constexpr uint32_t kRegRbA2dClearColorDw0     = 0x08C2Cu;
static constexpr uint32_t kRegRbAddrModeCntl         = 0x08E05u;
static constexpr uint32_t kRegRbCcuCntl              = 0x08E07u;
static constexpr uint32_t kRegRbNcModeCntl           = 0x08E08u;
static constexpr uint32_t kRegVpcAddrModeCntl        = 0x09601u;
static constexpr uint32_t kRegPcAddrModeCntl         = 0x09E01u;
static constexpr uint32_t kRegPcDbgEcoCntl           = 0x09E00u;
static constexpr uint32_t kRegVfdAddrModeCntl        = 0x0A601u;
static constexpr uint32_t kRegSpA2dOutputInfo        = 0x0ACC0u;
static constexpr uint32_t kRegSpAddrModeCntl         = 0x0AE01u;
static constexpr uint32_t kRegSpNcModeCntl           = 0x0AE02u;
static constexpr uint32_t kRegTpl1A2dSrcTexInfo      = 0x0B4C0u;
static constexpr uint32_t kRegTpl1A2dSrcTexSize      = 0x0B4C1u;
static constexpr uint32_t kRegTpl1A2dSrcTexBase      = 0x0B4C2u;
static constexpr uint32_t kRegTpl1A2dSrcTexPitch     = 0x0B4C4u;
static constexpr uint32_t kRegTpl1AddrModeCntl       = 0x0B601u;
static constexpr uint32_t kRegTpl1NcModeCntl         = 0x0B604u;
static constexpr uint32_t kRegTpl1BicubicWeightsBase = 0x0B608u;
static constexpr uint32_t kRegHlsqAddrModeCntl       = 0x0BE05u;

static constexpr uint32_t kRegRbbmSecvidTrustCntl    = 0x0F400u;
static constexpr uint32_t kRegRbbmSecvidTsbTrustBase = 0x0F800u;
static constexpr uint32_t kRegRbbmSecvidTsbTrustSize = 0x0F802u;
static constexpr uint32_t kRegRbbmSecvidTsbCntl      = 0x0F803u;
static constexpr uint32_t kRegRbbmSecvidTsbAddrMode  = 0x0F810u;

// RBBM_STATUS & RBBM_INT_0_MASK bits
static constexpr uint32_t kRbbmStatusCpAhbBusyCxMaster = (1u << 0);
static constexpr uint32_t kRbbmIntCpHwError            = (1u << 9);
static constexpr uint32_t kRbbmIntCpCacheFlushTs       = (1u << 20);
static constexpr uint32_t kRbbmIntHangDetect           = (1u << 23);
static constexpr uint32_t kA6xxIntMask = (1u << 1) | (1u << 6) | (1u << 9) | (1u << 13) | (1u << 14) | (1u << 15) |
                                         (1u << 20) | (1u << 22) | (1u << 23) | (1u << 24) | (1u << 25);

// ============================================================================
// GMU Register Dword Offsets (from GPU MMIO base; subtract gmuMmioOffset)
// ============================================================================

static constexpr uint32_t kRegGmuGxSptpracClkCtrl     = 0x1A880u;
static constexpr uint32_t kRegGmuCm3ItcmStart         = 0x1B400u;
static constexpr uint32_t kRegGmuCm3DtcmStart         = 0x1C400u;
static constexpr uint32_t kRegGmuCoreFwVersion        = 0x1D3F8u;
static constexpr uint32_t kRegGmuIcacheConfig         = 0x1F400u;
static constexpr uint32_t kRegGmuDcacheConfig         = 0x1F401u;
static constexpr uint32_t kRegGmuSysBusConfig         = 0x1F40Fu;
static constexpr uint32_t kRegGmuCm3Sysreset          = 0x1F800u;
static constexpr uint32_t kRegGmuCm3BootConfig        = 0x1F801u;
static constexpr uint32_t kRegGmuCm3FwInitResult      = 0x1F81Cu;
static constexpr uint32_t kRegGmuCm3Cfg               = 0x1F82Du;
static constexpr uint32_t kRegGmuCxPwrCounterEnable   = 0x1F840u;
static constexpr uint32_t kRegGmuCxPwrCounterSel0     = 0x1F841u;
static constexpr uint32_t kRegGmuAlwaysOnCounterL     = 0x1F888u;
static constexpr uint32_t kRegGmuAlwaysOnCounterH     = 0x1F889u;
static constexpr uint32_t kRegGmuPwrColInterFrameCtrl = 0x1F8C0u;
static constexpr uint32_t kRegGmuPwrColKeepalive      = 0x1F8C3u;
static constexpr uint32_t kRegGmuSptpracPwrClkStatus  = 0x1F8D0u;
static constexpr uint32_t kRegGmuRpmhCtrl             = 0x1F8E8u;
static constexpr uint32_t kRegGmuCxRpmhPowerState     = 0x1F8ECu;
static constexpr uint32_t kRegGmuCxFalIntf            = 0x1F8F0u;
static constexpr uint32_t kRegGmuCxFalnextIntf        = 0x1F8F1u;
static constexpr uint32_t kRegGmuCxPwrColCpMsg        = 0x1F900u;
static constexpr uint32_t kRegGmuCxPwrColCpResp       = 0x1F901u;
static constexpr uint32_t kRegGmuHfiCtrlStatus        = 0x1F980u;
static constexpr uint32_t kRegGmuHfiSfrAddr           = 0x1F982u;
static constexpr uint32_t kRegGmuHfiQtblInfo          = 0x1F984u;
static constexpr uint32_t kRegGmuHfiQtblAddr          = 0x1F985u;
static constexpr uint32_t kRegGmuHfiCtrlInit          = 0x1F986u;
static constexpr uint32_t kRegGmu2HostIntrClr         = 0x1F991u;
static constexpr uint32_t kRegGmu2HostIntrInfo        = 0x1F992u;
static constexpr uint32_t kRegGmu2HostIntrMask        = 0x1F993u;
static constexpr uint32_t kRegHost2GmuIntrSet         = 0x1F994u;
static constexpr uint32_t kRegGmuGeneral7             = 0x1F9CCu;

static constexpr uint32_t kRegGmuAoHostIntrClr      = 0x23B04u;
static constexpr uint32_t kRegGmuAoHostIntrStatus   = 0x23B05u;
static constexpr uint32_t kRegGmuAoHostIntrMask     = 0x23B06u;
static constexpr uint32_t kRegGmuRsccControlReq     = 0x23B07u;
static constexpr uint32_t kRegGmuRsccControlAck     = 0x23B08u;
static constexpr uint32_t kRegGmuAoCgcModeCntl      = 0x23B09u;
static constexpr uint32_t kRegGmuAoCgcDelayCntl     = 0x23B0Au;
static constexpr uint32_t kRegGmuAoCgcHystCntl      = 0x23B0Bu;
static constexpr uint32_t kRegGmuAoGpuCxBusyStatus  = 0x23B0Cu;
static constexpr uint32_t kRegGmuAoGpuCxBusyStatus2 = 0x23B0Du;
static constexpr uint32_t kRegGmuAoGpuCxBusyMask    = 0x23B0Eu;
static constexpr uint32_t kRegGmuAoAhbFenceCtrl     = 0x23B10u;
static constexpr uint32_t kRegGmuAhbFenceRange0     = 0x23B11u;
static constexpr uint32_t kRegGmuAhbFenceStatus     = 0x23B13u;
static constexpr uint32_t kRegGmuAhbFenceStatusClr  = 0x23B14u;

// RSCC Register Dword Offsets (from RSCC MMIO base)
static constexpr uint32_t kRegRsccRscStatus0Drv0    = 0x0004u;
static constexpr uint32_t kRegRsccPdcSeqStartAddr   = 0x0008u;
static constexpr uint32_t kRegRsccPdcMatchValueLo   = 0x0009u;
static constexpr uint32_t kRegRsccPdcMatchValueHi   = 0x000Au;
static constexpr uint32_t kRegRsccPdcSlaveIdDrv0    = 0x000Bu;
static constexpr uint32_t kRegRsccHiddenTcsCmd0Addr = 0x000Du;
static constexpr uint32_t kRegRsccHiddenTcsCmd0Data = 0x000Eu;
static constexpr uint32_t kRegRsccOverrideStartAddr = 0x0100u;
static constexpr uint32_t kRegRsccSeqBusyDrv0       = 0x0101u;
static constexpr uint32_t kRegRsccSeqMem0Drv0       = 0x0180u;

// PDC Register Dword Offsets (from PDC MMIO base)
static constexpr uint32_t kRegPdcGpuEnablePdc    = 0x1140u;
static constexpr uint32_t kRegPdcGpuSeqStartAddr = 0x1148u;

// ============================================================================
// PM4 Packet Encoding Helpers
// ============================================================================

static constexpr uint32_t kCpType4Pkt              = 0x40000000u;
static constexpr uint32_t kCpType7Pkt              = 0x70000000u;
static constexpr uint8_t  kPm4CpNop                = 0x10u;
static constexpr uint8_t  kPm4CpWaitForMe          = 0x13u;
static constexpr uint8_t  kPm4CpWaitForIdle        = 0x26u;
static constexpr uint8_t  kPm4CpBlit               = 0x2Cu;
static constexpr uint8_t  kPm4CpMemWrite           = 0x3Du;
static constexpr uint8_t  kPm4CpIndirectBuffer     = 0x3Fu;
static constexpr uint8_t  kPm4CpEventWrite         = 0x46u;
static constexpr uint8_t  kPm4CpMeInit             = 0x48u;
static constexpr uint8_t  kPm4CpSetProtMode        = 0x5Fu;
static constexpr uint8_t  kPm4CpSetMarker          = 0x65u;
static constexpr uint8_t  kPm4CpSetSecureMode      = 0x66u;
static constexpr uint32_t kPm4EventCacheFlushTs    = 0x04u;
static constexpr uint32_t kPm4EventCcuFlushColorTs = 0x1Du;
static constexpr uint32_t kPm4EventCacheInvalidate = 0x31u;
static constexpr uint32_t kPm4EventWriteIrq        = (1u << 31);
static constexpr uint32_t kPm4BlitOpScale          = 0x03u;
static constexpr uint32_t kPm4MarkerBlit2DScale    = 0x0Cu;
static constexpr uint32_t kA6xxFmt8888Unorm        = 0x30u;

inline uint32_t
Pm4Parity (uint32_t val)
{
  uint32_t nib =
    0xFu & (val ^ (val >> 4) ^ (val >> 8) ^ (val >> 12) ^ (val >> 16) ^ (val >> 20) ^ (val >> 24) ^ (val >> 28));
  return (0x9669u >> nib) & 1u;
}

inline uint32_t
Pm4Pkt4 (uint32_t reg, uint32_t cnt)
{
  return kCpType4Pkt | (cnt & 0x7Fu) | (Pm4Parity (cnt) << 7) | ((reg & 0x3FFFFu) << 8) | (Pm4Parity (reg) << 27);
}

inline uint32_t
Pm4Pkt7 (uint8_t opcode, uint16_t cnt)
{
  return kCpType7Pkt | ((uint32_t)cnt & 0x7FFFu) | (Pm4Parity (cnt) << 15) | (((uint32_t)opcode & 0x7Fu) << 16) |
         (Pm4Parity (opcode) << 23);
}

inline constexpr uint32_t
ProtectRdOnly (uint32_t reg, uint32_t len)
{
  return (((len & 0x3FFFu) << 18) | (reg & 0x3FFFFu));
}

inline constexpr uint32_t
ProtectNoRdWr (uint32_t reg, uint32_t len)
{
  return ((1u << 31) | ((len & 0x3FFFu) << 18) | (reg & 0x3FFFFu));
}

struct RegPair {
  uint32_t offset;
  uint32_t value;
};

static const RegPair kA690Hwcg[] = {
  {0x000B0u, 0x02222222u}, // RBBM_CLOCK_CNTL_SP0
  {0x000B4u, 0x02222220u}, // RBBM_CLOCK_CNTL2_SP0
  {0x000B8u, 0x00000080u}, // RBBM_CLOCK_DELAY_SP0
  {0x000BCu, 0x0000F3CFu}, // RBBM_CLOCK_HYST_SP0
  {0x000C0u, 0x22222222u}, // RBBM_CLOCK_CNTL_TP0
  {0x000C4u, 0x22222222u}, // RBBM_CLOCK_CNTL2_TP0
  {0x000C8u, 0x22222222u}, // RBBM_CLOCK_CNTL3_TP0
  {0x000CCu, 0x00022222u}, // RBBM_CLOCK_CNTL4_TP0
  {0x000D0u, 0x11111111u}, // RBBM_CLOCK_DELAY_TP0
  {0x000D4u, 0x11111111u}, // RBBM_CLOCK_DELAY2_TP0
  {0x000D8u, 0x11111111u}, // RBBM_CLOCK_DELAY3_TP0
  {0x000DCu, 0x00011111u}, // RBBM_CLOCK_DELAY4_TP0
  {0x000E0u, 0x77777777u}, // RBBM_CLOCK_HYST_TP0
  {0x000E4u, 0x77777777u}, // RBBM_CLOCK_HYST2_TP0
  {0x000E8u, 0x77777777u}, // RBBM_CLOCK_HYST3_TP0
  {0x000ECu, 0x00077777u}, // RBBM_CLOCK_HYST4_TP0
  {0x000F0u, 0x22222222u}, // RBBM_CLOCK_CNTL_RB0
  {0x000F4u, 0x01002222u}, // RBBM_CLOCK_CNTL2_RB0
  {0x000F8u, 0x00002220u}, // RBBM_CLOCK_CNTL_CCU0
  {0x00100u, 0x00040F00u}, // RBBM_CLOCK_HYST_RB_CCU0
  {0x00104u, 0x25222022u}, // RBBM_CLOCK_CNTL_RAC
  {0x00105u, 0x00005555u}, // RBBM_CLOCK_CNTL2_RAC
  {0x00106u, 0x00000011u}, // RBBM_CLOCK_DELAY_RAC
  {0x00107u, 0x00445044u}, // RBBM_CLOCK_HYST_RAC
  {0x00108u, 0x04222222u}, // RBBM_CLOCK_CNTL_TSE_RAS_RBBM
  {0x00111u, 0x00002222u}, // RBBM_CLOCK_MODE_VFD
  {0x00114u, 0x00222222u}, // RBBM_CLOCK_MODE_GPC
  {0x00117u, 0x00000002u}, // RBBM_CLOCK_DELAY_HLSQ_2
  {0x0011Bu, 0x00002222u}, // RBBM_CLOCK_MODE_HLSQ
  {0x00109u, 0x00004000u}, // RBBM_CLOCK_DELAY_TSE_RAS_RBBM
  {0x00112u, 0x00002222u}, // RBBM_CLOCK_DELAY_VFD
  {0x00115u, 0x00000200u}, // RBBM_CLOCK_DELAY_GPC
  {0x0011Cu, 0x00000000u}, // RBBM_CLOCK_DELAY_HLSQ
  {0x0010Au, 0x00000000u}, // RBBM_CLOCK_HYST_TSE_RAS_RBBM
  {0x00113u, 0x00000000u}, // RBBM_CLOCK_HYST_VFD
  {0x00116u, 0x04104004u}, // RBBM_CLOCK_HYST_GPC
  {0x0011Du, 0x00000000u}, // RBBM_CLOCK_HYST_HLSQ
  {0x00120u, 0x00000222u}, // RBBM_CLOCK_CNTL_TEX_FCHE
  {0x00121u, 0x00000111u}, // RBBM_CLOCK_DELAY_TEX_FCHE
  {0x00122u, 0x00000000u}, // RBBM_CLOCK_HYST_TEX_FCHE
  {0x0010Bu, 0x22222222u}, // RBBM_CLOCK_CNTL_UCHE
  {0x00110u, 0x00000004u}, // RBBM_CLOCK_HYST_UCHE
  {0x0010Fu, 0x00000002u}, // RBBM_CLOCK_DELAY_UCHE
  {0x000AEu, 0x8AA8AA82u}, // RBBM_CLOCK_CNTL
  {0x00533u, 0x00000182u}, // RBBM_ISDB_CNT
  {0x00044u, 0x00000000u}, // RBBM_RAC_THRESHOLD_CNT
  {0x00042u, 0x00000000u}, // RBBM_SP_HYST_CNT
  {0x00118u, 0x00000222u}, // RBBM_CLOCK_CNTL_GMU_GX
  {0x00119u, 0x00000111u}, // RBBM_CLOCK_DELAY_GMU_GX
  {0x0011Au, 0x00000555u}, // RBBM_CLOCK_HYST_GMU_GX
};

static const uint32_t kA690ProtectRegs[] = {
  ProtectRdOnly (0x00000u, 0x004FFu), ProtectRdOnly (0x00501u, 0x00001u), ProtectRdOnly (0x0050Bu, 0x002F4u),
  ProtectNoRdWr (0x0050Eu, 0x00000u), ProtectNoRdWr (0x00510u, 0x00000u), ProtectNoRdWr (0x00534u, 0x00000u),
  ProtectNoRdWr (0x00800u, 0x00082u), ProtectNoRdWr (0x008A0u, 0x00008u), ProtectNoRdWr (0x008ABu, 0x00024u),
  ProtectRdOnly (0x008DEu, 0x000AEu), ProtectNoRdWr (0x00900u, 0x0004Du), ProtectNoRdWr (0x0098Du, 0x00272u),
  ProtectNoRdWr (0x00E00u, 0x00001u), ProtectNoRdWr (0x00E03u, 0x0000Cu), ProtectNoRdWr (0x03C00u, 0x000C3u),
  ProtectRdOnly (0x03CC4u, 0x01FFFu), ProtectNoRdWr (0x08630u, 0x001CFu), ProtectNoRdWr (0x08E00u, 0x00000u),
  ProtectNoRdWr (0x08E08u, 0x00007u), ProtectNoRdWr (0x08E50u, 0x0001Fu), ProtectNoRdWr (0x08E80u, 0x0027Fu),
  ProtectNoRdWr (0x09624u, 0x001DBu), ProtectNoRdWr (0x09E60u, 0x00011u), ProtectNoRdWr (0x09E78u, 0x00187u),
  ProtectNoRdWr (0x0A630u, 0x001CFu), ProtectNoRdWr (0x0AE02u, 0x00000u), ProtectNoRdWr (0x0AE50u, 0x0012Fu),
  ProtectNoRdWr (0x0B604u, 0x00000u), ProtectNoRdWr (0x0B608u, 0x00006u), ProtectNoRdWr (0x0BE02u, 0x00001u),
  ProtectNoRdWr (0x0BE20u, 0x0015Fu), ProtectNoRdWr (0x0D000u, 0x005FFu), ProtectNoRdWr (0x0F000u, 0x00BFFu),
  ProtectRdOnly (0x0FC00u, 0x01FFFu), ProtectNoRdWr (0x11C00u, 0x00000u), // Infinite range
};

// ============================================================================
// Sub-component Classes
// ============================================================================

class CmdDb {
public:
  bool     init (uint64_t physAddr, uint64_t size);
  void     cleanup ();
  uint32_t readAddr (const char *id) const;
  bool     readAuxData (const char *id, const uint8_t **outData, uint32_t *outLen) const;
  bool     buildArcVotes (const uint32_t *oppLevels, uint32_t count, const char *priId, const char *secId,
                          uint32_t *outVotes) const;

private:
  uint8_t *mBuf  = nullptr;
  uint64_t mSize = 0;
};

class Gpucc {
public:
  bool init (uint64_t physAddr, uint64_t size);
  void cleanup ();
  bool enableClocks ();

private:
  IOMemoryDescriptor *mDesc = nullptr;
  IOMemoryMap        *mMap  = nullptr;
  volatile uint8_t   *mBase = nullptr;
  uint64_t            mSize = 0;

  uint32_t rd32 (uint32_t off) const
  {
    return *(volatile uint32_t *)(mBase + off);
  }
  void wr32 (uint32_t off, uint32_t val)
  {
    *(volatile uint32_t *)(mBase + off) = val;
  }
  bool enableGdsc (uint32_t reg);
  bool setRcg (uint32_t cmdReg, uint32_t srcSel, uint32_t hidDiv);
  bool enableCbcr (uint32_t reg, bool delayOnly);
  void configureLucidPll (uint32_t baseOff, uint32_t lVal, uint32_t alphaVal);
};

class GpuSmmu {
public:
  static constexpr uint32_t kMaxL3Tables   = 1024u;
  static constexpr uint32_t kMaxIovaAllocs = 8192u;
  static constexpr uint64_t kDynIovaBase   = 0x02000000ULL;
  static constexpr uint64_t kDynIovaLimit  = 0x7E000000ULL;

  struct IovaRegion {
    uint64_t base;
    uint64_t size;
  };

  struct Domain {
    int32_t                   cbIndex               = -1;
    IOBufferMemoryDescriptor *l1Desc                = nullptr;
    uint64_t                 *l1Va                  = nullptr;
    uint64_t                  l1Phys                = 0;
    IOBufferMemoryDescriptor *l2Desc[2]             = {nullptr, nullptr};
    uint64_t                 *l2Va[2]               = {nullptr, nullptr};
    uint64_t                  l2Phys[2]             = {0, 0};
    IOBufferMemoryDescriptor *l3Descs[kMaxL3Tables] = {};
    uint64_t                 *l3Va[kMaxL3Tables]    = {};
    uint32_t                  l3Key[kMaxL3Tables]   = {};
    uint64_t                 *l3ByKey[kMaxL3Tables] = {};
    uint32_t                  l3Count               = 0;
  };

  bool    init (uint64_t physAddr, uint64_t size);
  void    cleanup ();
  int32_t gpuCbIndex () const
  {
    return mGpuDomain.cbIndex;
  }
  int32_t gmuCbIndex () const
  {
    return mGmuDomain.cbIndex;
  }
  uint64_t allocGpuIova (uint64_t size);
  void     freeGpuIova (uint64_t iova, uint64_t size);
  bool     mapGpuBuffer (IOMemoryDescriptor *mem, uint64_t iova, uint64_t size, bool cached, bool privileged = false);
  void     unmapGpuBuffer (uint64_t iova, uint64_t size);
  bool     mapGmuBuffer (IOMemoryDescriptor *mem, uint64_t iova, uint64_t size, bool cached, bool privileged = false);
  void     dumpFaults (const char *tag) const;
  void     clearGpuFaults ();

private:
  IOMemoryDescriptor *mDesc                    = nullptr;
  IOMemoryMap        *mMap                     = nullptr;
  volatile uint8_t   *mBase                    = nullptr;
  uint64_t            mSize                    = 0;
  uint32_t            mPageSize                = 0x1000u;
  uint32_t            mNumPages                = 0;
  uint32_t            mNumSmr                  = 0;
  uint32_t            mNumCb                   = 0;
  IOLock             *mLock                    = nullptr;
  IovaRegion          mRegions[kMaxIovaAllocs] = {};
  uint32_t            mRegionCount             = 0;
  Domain              mGpuDomain;
  Domain              mGmuDomain;

  uint32_t rd32 (uint64_t off) const
  {
    return *(volatile uint32_t *)(mBase + off);
  }
  void wr32 (uint64_t off, uint32_t val)
  {
    *(volatile uint32_t *)(mBase + off) = val;
  }
  void wr64 (uint64_t off, uint64_t val)
  {
    wr32 (off, (uint32_t)(val & 0xFFFFFFFFULL));
    wr32 (off + 4u, (uint32_t)(val >> 32));
  }
  uint64_t gr1Off (uint32_t reg) const
  {
    return (uint64_t)mPageSize + reg;
  }
  uint64_t cbOff (uint32_t cb, uint32_t reg) const
  {
    return (uint64_t)(mNumPages + cb) * (uint64_t)mPageSize + reg;
  }

  void tlbSyncGlobal ();
  void tlbSyncCb (uint32_t cb);
  bool initDomain (Domain &dom, int32_t preferredCb, int32_t excludeCb);
  void freeDomain (Domain &dom);
  bool bindStreamId (uint16_t sid, uint16_t mask, uint32_t cb);
  bool mapDomainBuffer (Domain &dom, IOMemoryDescriptor *mem, uint64_t iova, uint64_t size, bool cached,
                        bool privileged);
};

class Scm {
public:
  static bool isCallAvailable (uint32_t svc, uint32_t cmd);
  static int  setGpuSmmuAperture (uint32_t contextBank);
  static int  loadZapShader (const uint8_t *fwData, uint32_t fwLen, uint64_t pilPhys, uint64_t pilSize);
};

struct GmuBo {
  IOBufferMemoryDescriptor *desc = nullptr;
  uint8_t                  *virt = nullptr;
  uint64_t                  iova = 0;
  uint64_t                  size = 0;
};

class Gmu {
public:
  bool     init (uint64_t gpuBasePhys, uint64_t gmuPhys, uint64_t gmuSize, uint64_t rsccPhys, uint64_t rsccSize,
                 uint64_t pdcPhys, uint64_t pdcSize, GpuSmmu *smmu, const CmdDb *cmdDb);
  void     cleanup ();
  bool     bootAndStartHfi (const uint8_t *gmuFw, uint32_t gmuFwLen, volatile uint8_t *gpuMmio);
  bool     setOobGpu ();
  void     clearOobGpu ();
  bool     gxIsOn () const;
  bool     isIdle () const;
  uint32_t rd32 (uint32_t gpuDwordOff) const;
  void     wr32 (uint32_t gpuDwordOff, uint32_t val);
  void     rmw32 (uint32_t gpuDwordOff, uint32_t mask, uint32_t setBits);
  void     dumpState (const char *tag) const;

private:
  IOMemoryDescriptor *mGmuDesc = nullptr;
  IOMemoryMap        *mGmuMap  = nullptr;
  volatile uint8_t   *mGmuBase = nullptr;
  uint32_t            mMmioOff = 0;

  IOMemoryDescriptor *mRsccDesc = nullptr;
  IOMemoryMap        *mRsccMap  = nullptr;
  volatile uint8_t   *mRsccBase = nullptr;

  IOMemoryDescriptor *mPdcDesc = nullptr;
  IOMemoryMap        *mPdcMap  = nullptr;
  volatile uint8_t   *mPdcBase = nullptr;

  GpuSmmu     *mSmmu  = nullptr;
  const CmdDb *mCmdDb = nullptr;

  GmuBo mIcache;
  GmuBo mDummy;
  GmuBo mLog;
  GmuBo mHfi;
  GmuBo mDebug;

  uint32_t mHfiSeq         = 0;
  uint32_t mNrGpuOpp       = 0;
  uint32_t mNrGmuOpp       = 0;
  uint32_t mGpuFreqKhz[16] = {};
  uint32_t mGxVotes[16]    = {};
  uint32_t mGmuFreqKhz[4]  = {};
  uint32_t mCxVotes[4]     = {};

  bool allocBo (GmuBo &bo, uint64_t iova, uint64_t size, const char *name, bool privileged);
  void freeBo (GmuBo &bo);
  void initHfiQueues ();
  void initRpmh ();
  bool loadFirmware (const uint8_t *fw, uint32_t fwLen);
  bool hfiSendMsg (uint32_t msgId, void *msg, uint32_t msgBytes);
  bool hfiSendPerfTable ();
  bool hfiSendBwTable ();
  bool hfiSendCoreFwStart ();
  bool hfiSendStart ();
  bool hfiSetFreq (uint32_t freqIdx, uint32_t bwIdx);
};

} // namespace Adreno

#endif // AC_QCOM_ADRENO_REGS_H_
