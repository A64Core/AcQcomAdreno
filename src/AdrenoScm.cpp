/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * Based on Linux drivers/firmware/qcom/qcom_scm.c and drivers/soc/qcom/mdt_loader.c:
 *   Copyright (c) 2010, 2015, 2019, The Linux Foundation. All rights reserved.
 *   Copyright (c) 2015, Linaro Limited
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "AdrenoRegs.h"

#include <string.h>

namespace Adreno {

namespace {

// ARM SMCCC & Qualcomm SCM constants
static constexpr uint32_t kSmcccFastCall = (1u << 31);
static constexpr uint32_t kSmcccStdCall  = (0u << 31);
static constexpr uint32_t kSmcccSmc64    = (1u << 30);
static constexpr uint32_t kSmcccOwnerSip = (2u << 24);

static constexpr uint32_t kScmSvcPil       = 0x02u;
static constexpr uint32_t kScmPasInitImage = 0x01u;
static constexpr uint32_t kScmPasMemSetup  = 0x02u;
static constexpr uint32_t kScmPasAuthReset = 0x05u;

static constexpr uint32_t kScmSvcInfo       = 0x06u;
static constexpr uint32_t kScmInfoCallAvail = 0x01u;

static constexpr uint32_t kScmSvcMp             = 0x0Cu;
static constexpr uint32_t kScmMpApertureId      = 0x1Bu;
static constexpr uint32_t kScmMpShmBridgeEnable = 0x1Cu;
static constexpr uint32_t kScmMpShmBridgeDelete = 0x1Du;
static constexpr uint32_t kScmMpShmBridgeCreate = 0x1Eu;

static constexpr uint64_t kScmPermRw           = 0x6ULL;
static constexpr uint64_t kScmVmidHlos         = 0x3ULL;
static constexpr uint32_t kShmBridgeNumVmShift = 9u;
static constexpr uint64_t kShmBridgeNotSupp    = 4ULL;

static constexpr uint32_t kScmArgVal = 0u;
static constexpr uint32_t kScmArgRw  = 2u;

static constexpr int64_t  kScmInterrupted = 1;
static constexpr int64_t  kScmV2Ebusy     = -12;
static constexpr uint32_t kGpuPasId       = 13u;

// ELF32 & Qualcomm MDT segment flags
static constexpr uint32_t kPtLoad          = 1u;
static constexpr uint32_t kQcomMdtTypeMask = (7u << 24);
static constexpr uint32_t kQcomMdtTypeHash = (2u << 24);
static constexpr uint32_t kQcomMdtReloc    = (1u << 27);

struct __attribute__ ((packed)) Elf32Hdr {
  uint8_t  eIdent[16];
  uint16_t eType;
  uint16_t eMachine;
  uint32_t eVersion;
  uint32_t eEntry;
  uint32_t ePhoff;
  uint32_t eShoff;
  uint32_t eFlags;
  uint16_t eEhsize;
  uint16_t ePhentsize;
  uint16_t ePhnum;
  uint16_t eShentsize;
  uint16_t eShnum;
  uint16_t eShstrndx;
};

struct __attribute__ ((packed)) Elf32Phdr {
  uint32_t pType;
  uint32_t pOffset;
  uint32_t pVaddr;
  uint32_t pPaddr;
  uint32_t pFilesz;
  uint32_t pMemsz;
  uint32_t pFlags;
  uint32_t pAlign;
};

struct SmcRes {
  uint64_t a0;
  uint64_t a1;
  uint64_t a2;
  uint64_t a3;
  uint64_t a6;
};

static inline uint32_t
ScmFnid (uint32_t svc, uint32_t cmd)
{
  return ((svc & 0xFFu) << 8) | (cmd & 0xFFu);
}

static inline uint32_t
ScmArgInfo (uint32_t n, uint32_t t0 = 0, uint32_t t1 = 0, uint32_t t2 = 0, uint32_t t3 = 0)
{
  return (n & 0xFu) | ((t0 & 0x3u) << 4) | ((t1 & 0x3u) << 6) | ((t2 & 0x3u) << 8) | ((t3 & 0x3u) << 10);
}

static void
SmcInvokeRaw (uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, SmcRes *res)
{
  register uint64_t x0 __asm__ ("x0") = a0;
  register uint64_t x1 __asm__ ("x1") = a1;
  register uint64_t x2 __asm__ ("x2") = a2;
  register uint64_t x3 __asm__ ("x3") = a3;
  register uint64_t x4 __asm__ ("x4") = a4;
  register uint64_t x5 __asm__ ("x5") = a5;
  register uint64_t x6 __asm__ ("x6") = a6;
  register uint64_t x7 __asm__ ("x7") = 0;

  __asm__ volatile ("smc #0"
                    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                    :
                    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");

  res->a0 = x0;
  res->a1 = x1;
  res->a2 = x2;
  res->a3 = x3;
  res->a6 = x6;
}

static int
ScmCall (uint32_t svc, uint32_t cmd, uint32_t argInfo, uint64_t arg0, uint64_t arg1, uint64_t arg2, uint64_t arg3,
         bool fastCall, SmcRes *outRes)
{
  uint64_t fid = (fastCall ? kSmcccFastCall : kSmcccStdCall) | kSmcccSmc64 | kSmcccOwnerSip | ScmFnid (svc, cmd);
  SmcRes   res = {};

  for (uint32_t busyTry = 0; busyTry < 20u; busyTry++) {
    uint64_t curA0   = fid;
    uint64_t curA6   = 0;
    uint32_t intrTry = 0;

    do {
      SmcInvokeRaw (curA0, argInfo, arg0, arg1, arg2, arg3, curA6, &res);
      if ((int64_t)res.a0 == kScmInterrupted) {
        curA0 = res.a0;
        curA6 = res.a6;
        intrTry++;
      }
    } while (((int64_t)res.a0 == kScmInterrupted) && (intrTry < 1000u));

    if ((int64_t)res.a0 == kScmV2Ebusy) {
      IOSleep (10);
      continue;
    }
    break;
  }

  if (outRes != nullptr) {
    *outRes = res;
  }

  return (int)(int64_t)res.a0;
}

static bool
PhdrIsLoadable (const Elf32Phdr &ph)
{
  if (ph.pType != kPtLoad) {
    return false;
  }
  if ((ph.pFlags & kQcomMdtTypeMask) == kQcomMdtTypeHash) {
    return false;
  }
  return ph.pMemsz != 0u;
}

static bool
ShmBridgeEnable ()
{
  if (!Scm::isCallAvailable (kScmSvcMp, kScmMpShmBridgeEnable) ||
      !Scm::isCallAvailable (kScmSvcMp, kScmMpShmBridgeCreate)) {
    IOLog ("AcQcomAdreno: SCM SHM bridge not advertised\n");
    return false;
  }

  SmcRes res = {};
  int    ret = ScmCall (kScmSvcMp, kScmMpShmBridgeEnable, ScmArgInfo (0u), 0, 0, 0, 0, false, &res);
  IOLog ("AcQcomAdreno: SCM SHM_BRIDGE_ENABLE -> ret=%d a1=0x%llx\n", ret, (unsigned long long)res.a1);
  if (ret != 0) {
    return false;
  }
  return (res.a1 != kShmBridgeNotSupp);
}

static bool
ShmBridgeCreate (uint64_t phys, uint64_t size, uint64_t *outHandle)
{
  *outHandle            = 0ULL;
  uint64_t pfnAndNsPerm = (phys & ~0xFFFULL) | kScmPermRw;
  uint64_t ipfnAndSPerm = (phys & ~0xFFFULL) | kScmPermRw;
  uint64_t sizeAndFlags = ((size + 0xFFFULL) & ~0xFFFULL) | (1ULL << kShmBridgeNumVmShift);
  SmcRes   res          = {};
  int      ret = ScmCall (kScmSvcMp, kScmMpShmBridgeCreate, ScmArgInfo (4u), pfnAndNsPerm, ipfnAndSPerm, sizeAndFlags,
                          kScmVmidHlos, false, &res);
  IOLog ("AcQcomAdreno: SCM SHM_BRIDGE_CREATE(phys=0x%llx, sz=0x%llx) -> ret=%d a1=0x%llx handle=0x%llx\n",
         (unsigned long long)phys, (unsigned long long)size, ret, (unsigned long long)res.a1,
         (unsigned long long)res.a2);
  if ((ret == 0) && (res.a1 == 0ULL)) {
    *outHandle = res.a2;
    return true;
  }
  return false;
}

static void
ShmBridgeDelete (uint64_t handle)
{
  if (handle == 0ULL) {
    return;
  }
  SmcRes res = {};
  int    ret = ScmCall (kScmSvcMp, kScmMpShmBridgeDelete, ScmArgInfo (1u), handle, 0, 0, 0, false, &res);
  if ((ret != 0) || (res.a1 != 0ULL)) {
    IOLog ("AcQcomAdreno: SCM SHM_BRIDGE_DELETE(0x%llx) -> ret=%d a1=0x%llx\n", (unsigned long long)handle, ret,
           (unsigned long long)res.a1);
  }
}

} // namespace

bool
Scm::isCallAvailable (uint32_t svc, uint32_t cmd)
{
  uint64_t target = (uint64_t)ScmFnid (svc, cmd) | (uint64_t)kSmcccOwnerSip;
  SmcRes   res    = {};
  int      ret    = ScmCall (kScmSvcInfo, kScmInfoCallAvail, ScmArgInfo (1u), target, 0, 0, 0, true, &res);
  return (ret == 0) && (res.a1 == 1ULL);
}

int
Scm::setGpuSmmuAperture (uint32_t contextBank)
{
  if (!isCallAvailable (kScmSvcMp, kScmMpApertureId)) {
    IOLog ("AcQcomAdreno: SCM set_gpu_smmu_aperture not available\n");
    return -4;
  }

  SmcRes   res  = {};
  uint64_t arg0 = 0xFFFF0000ULL | (contextBank & 0xFFFFu);
  int ret = ScmCall (kScmSvcMp, kScmMpApertureId, ScmArgInfo (4u), arg0, 0xFFFFFFFFULL, 0xFFFFFFFFULL, 0xFFFFFFFFULL,
                     false, &res);
  IOLog ("AcQcomAdreno: SCM set_gpu_smmu_aperture(cb=%u) -> ret=%d a1=0x%llx\n", contextBank, ret,
         (unsigned long long)res.a1);
  return (ret != 0) ? ret : (int)(int64_t)res.a1;
}

int
Scm::loadZapShader (const uint8_t *fwData, uint32_t fwLen, uint64_t pilPhys, uint64_t pilSize)
{
  if ((fwData == nullptr) || (fwLen < sizeof (Elf32Hdr)) || (pilPhys == 0ULL) || (pilSize == 0ULL)) {
    IOLog ("AcQcomAdreno: zap shader missing input (fw=%p len=%u pil=0x%llx/0x%llx)\n", fwData, fwLen,
           (unsigned long long)pilPhys, (unsigned long long)pilSize);
    return -2;
  }

  const Elf32Hdr *ehdr = reinterpret_cast<const Elf32Hdr *> (fwData);
  if ((ehdr->eIdent[0] != 0x7Fu) || (ehdr->eIdent[1] != 'E') || (ehdr->eIdent[2] != 'L') || (ehdr->eIdent[3] != 'F') ||
      (ehdr->ePhentsize != sizeof (Elf32Phdr)) || (ehdr->ePhnum < 2u) ||
      ((uint64_t)ehdr->ePhoff + (uint64_t)ehdr->ePhnum * sizeof (Elf32Phdr) > fwLen)) {
    IOLog ("AcQcomAdreno: zap shader invalid ELF32 header\n");
    return -2;
  }

  const Elf32Phdr *phdrs    = reinterpret_cast<const Elf32Phdr *> (fwData + ehdr->ePhoff);
  uint32_t         hashSeg  = 0;
  uint64_t         minAddr  = ~0ULL;
  uint64_t         maxAddr  = 0;
  bool             relocate = false;

  for (uint32_t i = 0; i < ehdr->ePhnum; i++) {
    const Elf32Phdr &ph = phdrs[i];
    if ((i > 0u) && (hashSeg == 0u) && ((ph.pFlags & kQcomMdtTypeMask) == kQcomMdtTypeHash)) {
      hashSeg = i;
    }
    if (!PhdrIsLoadable (ph)) {
      continue;
    }
    if ((ph.pFlags & kQcomMdtReloc) != 0u) {
      relocate = true;
    }
    if (ph.pPaddr < minAddr) {
      minAddr = ph.pPaddr;
    }
    uint64_t segEnd = ((uint64_t)ph.pPaddr + ph.pMemsz + 0xFFFULL) & ~0xFFFULL;
    if (segEnd > maxAddr) {
      maxAddr = segEnd;
    }
  }

  if ((hashSeg == 0u) || (minAddr >= maxAddr)) {
    IOLog ("AcQcomAdreno: zap shader missing hash or loadable segment (hashSeg=%u)\n", hashSeg);
    return -2;
  }

  uint64_t reqMemSize = maxAddr - minAddr;
  if (reqMemSize > pilSize) {
    IOLog ("AcQcomAdreno: zap shader size 0x%llx exceeds pil_gpu_mem 0x%llx\n", (unsigned long long)reqMemSize,
           (unsigned long long)pilSize);
    return -5;
  }

  uint32_t ehdrSize = phdrs[0].pFilesz;
  uint32_t hashSize = phdrs[hashSeg].pFilesz;
  uint32_t hashOff  = ((ehdrSize + hashSize) == fwLen) ? ehdrSize : phdrs[hashSeg].pOffset;
  if ((ehdrSize > fwLen) || ((uint64_t)hashOff + hashSize > fwLen)) {
    IOLog ("AcQcomAdreno: zap shader truncated metadata/hash\n");
    return -2;
  }

  // Enable TrustZone SHM Bridge (required on EL2/non-QHEE platforms so TZ accepts NS metadata & PIL buffers).
  bool useShmBridge = ShmBridgeEnable ();

  // Allocate physically contiguous 4 KiB-aligned normal RAM buffer for PAS_INIT_IMAGE metadata
  // and clean/invalidate before SMC so TrustZone sees the exact payload without Device alignment traps.
  uint32_t                  metaLen   = ehdrSize + hashSize;
  uint32_t                  allocSize = (metaLen + 0xFFFu) & ~0xFFFu;
  IOBufferMemoryDescriptor *metaDesc  = IOBufferMemoryDescriptor::inTaskWithPhysicalMask (
    kernel_task, kIOMemoryPhysicallyContiguous | kIODirectionInOut, allocSize, 0x00000000FFFFF000ULL);
  if ((metaDesc == nullptr) || (metaDesc->prepare () != kIOReturnSuccess)) {
    if (metaDesc != nullptr) {
      metaDesc->release ();
    }
    IOLog ("AcQcomAdreno: zap shader metadata buffer alloc failed\n");
    return -5;
  }

  IOByteCount segLen   = 0;
  uint64_t    metaPhys = (uint64_t)metaDesc->getPhysicalSegment (0, &segLen, kIOMemoryMapperNone);
  uint8_t    *metaVa   = reinterpret_cast<uint8_t *> (metaDesc->getBytesNoCopy ());
  if ((metaPhys == 0ULL) || (segLen < allocSize) || (metaVa == nullptr)) {
    metaDesc->complete ();
    metaDesc->release ();
    return -5;
  }

  memset (metaVa, 0, allocSize);
  memcpy (metaVa, fwData, ehdrSize);
  memcpy (metaVa + ehdrSize, fwData + hashOff, hashSize);
  CleanInvalidateVa ((uint64_t)(uintptr_t)metaVa, allocSize);

  uint64_t metaBridgeHandle = 0ULL;
  if (useShmBridge) {
    (void)ShmBridgeCreate (metaPhys, allocSize, &metaBridgeHandle);
  }

  SmcRes res = {};
  int    ret = ScmCall (kScmSvcPil, kScmPasInitImage, ScmArgInfo (2u, kScmArgVal, kScmArgRw), kGpuPasId, metaPhys, 0, 0,
                        false, &res);
  IOLog ("AcQcomAdreno: SCM PAS_INIT_IMAGE(pas=%u, phys=0x%llx, len=%u) -> ret=%d a1=0x%llx\n", kGpuPasId,
         (unsigned long long)metaPhys, metaLen, ret, (unsigned long long)res.a1);
  if (metaBridgeHandle != 0ULL) {
    ShmBridgeDelete (metaBridgeHandle);
  }
  metaDesc->complete ();
  metaDesc->release ();
  if ((ret != 0) || (res.a1 != 0ULL)) {
    return (ret != 0) ? ret : (int)(int64_t)res.a1;
  }

  if (relocate) {
    res = {};
    ret = ScmCall (kScmSvcPil, kScmPasMemSetup, ScmArgInfo (3u), kGpuPasId, pilPhys, reqMemSize, 0, false, &res);
    IOLog ("AcQcomAdreno: SCM PAS_MEM_SETUP(pas=%u, phys=0x%llx, sz=0x%llx) -> ret=%d a1=0x%llx\n", kGpuPasId,
           (unsigned long long)pilPhys, (unsigned long long)reqMemSize, ret, (unsigned long long)res.a1);
    if ((ret != 0) || (res.a1 != 0ULL)) {
      return (ret != 0) ? ret : (int)(int64_t)res.a1;
    }
  }

  // Copy PT_LOAD segments into pil_gpu_mem via byte/word-safe writes (never unaligned memcpy on Device/WC mappings),
  // flush caches, and unmap before TrustZone locks the region.
  IOMemoryDescriptor *pilDesc = IOMemoryDescriptor::withPhysicalAddress (pilPhys, reqMemSize, kIODirectionInOut);
  if (pilDesc == nullptr) {
    return -5;
  }
  IOMemoryMap *pilMap = pilDesc->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
  if (pilMap == nullptr) {
    pilDesc->release ();
    return -5;
  }

  volatile uint8_t *pilVa    = reinterpret_cast<volatile uint8_t *> (pilMap->getVirtualAddress ());
  uint64_t          relocRef = relocate ? minAddr : pilPhys;

  volatile uint32_t *pil32 = reinterpret_cast<volatile uint32_t *> (pilVa);
  for (uint64_t w = 0; w < (reqMemSize >> 2); w++) {
    pil32[w] = 0u;
  }

  for (uint32_t i = 0; i < ehdr->ePhnum; i++) {
    const Elf32Phdr &ph = phdrs[i];
    if (!PhdrIsLoadable (ph)) {
      continue;
    }
    if ((ph.pPaddr < relocRef) || ((ph.pPaddr - relocRef) + ph.pMemsz > reqMemSize) || (ph.pFilesz > ph.pMemsz) ||
        ((uint64_t)ph.pOffset + ph.pFilesz > fwLen)) {
      pilMap->release ();
      pilDesc->release ();
      IOLog ("AcQcomAdreno: zap shader segment %u out of bounds\n", i);
      return -2;
    }
    uint64_t dstOff = ph.pPaddr - relocRef;
    for (uint32_t b = 0; b < ph.pFilesz; b++) {
      pilVa[dstOff + b] = fwData[ph.pOffset + b];
    }
    for (uint32_t b = ph.pFilesz; b < ph.pMemsz; b++) {
      pilVa[dstOff + b] = 0u;
    }
  }

  __asm__ volatile ("dsb sy" ::: "memory");
  pilMap->release ();
  pilDesc->release ();

  uint64_t pilBridgeHandle = 0ULL;
  if (useShmBridge) {
    (void)ShmBridgeCreate (pilPhys, reqMemSize, &pilBridgeHandle);
  }

  res = {};
  ret = ScmCall (kScmSvcPil, kScmPasAuthReset, ScmArgInfo (1u), kGpuPasId, 0, 0, 0, false, &res);
  IOLog ("AcQcomAdreno: SCM PAS_AUTH_AND_RESET(pas=%u) -> ret=%d a1=0x%llx\n", kGpuPasId, ret,
         (unsigned long long)res.a1);
  if (pilBridgeHandle != 0ULL) {
    ShmBridgeDelete (pilBridgeHandle);
  }
  return (ret != 0) ? ret : (int)(int64_t)res.a1;
}

} // namespace Adreno
