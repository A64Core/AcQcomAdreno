/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * Based on ARM SMMUv2 architecture and Linux drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c:
 *   Copyright (c) 2019, The Linux Foundation. All rights reserved.
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "AdrenoRegs.h"

#include <string.h>

namespace Adreno {

namespace {

// ARM SMMU-500 (SMMUv2) GR0 offsets
static constexpr uint32_t kSmmuCr0         = 0x0000u;
static constexpr uint32_t kSmmuIdr0        = 0x0020u;
static constexpr uint32_t kSmmuIdr1        = 0x0024u;
static constexpr uint32_t kSmmuIdr2        = 0x0028u;
static constexpr uint32_t kSmmuGfsr        = 0x0048u;
static constexpr uint32_t kSmmuGfsynr0     = 0x0050u;
static constexpr uint32_t kSmmuGfsynr1     = 0x0054u;
static constexpr uint32_t kSmmuTlbiAllNsnh = 0x0060u;
static constexpr uint32_t kSmmuTlbGsync    = 0x0070u;
static constexpr uint32_t kSmmuTlbGstatus  = 0x0074u;
static constexpr uint32_t kSmmuSmrBase     = 0x0800u;
static constexpr uint32_t kSmmuS2crBase    = 0x0C00u;

// GR1 offsets (base + pageSize)
static constexpr uint32_t kSmmuCbarBase  = 0x0000u;
static constexpr uint32_t kSmmuCba2rBase = 0x0800u;

// Context Bank offsets
static constexpr uint32_t kCbSctlr     = 0x0000u;
static constexpr uint32_t kCbTcr2      = 0x0010u;
static constexpr uint32_t kCbTtbr0     = 0x0020u;
static constexpr uint32_t kCbTcr       = 0x0030u;
static constexpr uint32_t kCbMair0     = 0x0038u;
static constexpr uint32_t kCbMair1     = 0x003Cu;
static constexpr uint32_t kCbFsr       = 0x0058u;
static constexpr uint32_t kCbFar       = 0x0060u;
static constexpr uint32_t kCbFsynr0    = 0x0068u;
static constexpr uint32_t kCbTlbiAll   = 0x0618u;
static constexpr uint32_t kCbTlbSync   = 0x07F0u;
static constexpr uint32_t kCbTlbStatus = 0x07F4u;

static constexpr uint32_t kCr0ClientPd = (1u << 0);
static constexpr uint32_t kCr0Gfre     = (1u << 1);
static constexpr uint32_t kCr0Gfie     = (1u << 2);
static constexpr uint32_t kCr0Gcfgfre  = (1u << 4);
static constexpr uint32_t kCr0Gcfgfie  = (1u << 5);
static constexpr uint32_t kCr0Usfcfg   = (1u << 10);
static constexpr uint32_t kCr0Smcfcfg  = (1u << 21);

static constexpr uint32_t kSmrValid   = (1u << 31);
static constexpr uint32_t kCbarTypeS1 = (1u << 16);
static constexpr uint32_t kCba2rVa64  = (1u << 0);
static constexpr uint32_t kCbSctlrM   = (1u << 0);
static constexpr uint32_t kCbSctlrTre = (1u << 1);
static constexpr uint32_t kCbSctlrAfe = (1u << 2);

static constexpr uint16_t kGpuSmmuSidMask = 0x0C00u;
static constexpr uint16_t kGpuSid0        = 0u;
static constexpr uint16_t kGpuSid1        = 1u;
static constexpr uint16_t kGmuSid         = 5u;

static IOBufferMemoryDescriptor *
AllocPageTable (uint64_t **outVa, uint64_t *outPhys)
{
  IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask (
    kernel_task, kIOMemoryPhysicallyContiguous | kIODirectionInOut, 4096u, 0x000000FFFFFFF000ULL);
  if (desc == nullptr) {
    return nullptr;
  }

  if (desc->prepare () != kIOReturnSuccess) {
    desc->release ();
    return nullptr;
  }

  IOByteCount segLen = 0;
  uint64_t    pa     = (uint64_t)desc->getPhysicalSegment (0, &segLen, kIOMemoryMapperNone);
  void       *va     = desc->getBytesNoCopy ();
  if ((pa == 0ULL) || (segLen < 4096u) || (va == nullptr)) {
    desc->release ();
    return nullptr;
  }

  memset (va, 0, 4096u);
  CleanVa ((uint64_t)(uintptr_t)va, 4096u);

  *outVa   = reinterpret_cast<uint64_t *> (va);
  *outPhys = pa;
  return desc;
}

} // namespace

void
GpuSmmu::tlbSyncGlobal ()
{
  wr32 (kSmmuTlbGsync, 0u);
  for (uint32_t i = 0; i < 10000u; i++) {
    if ((rd32 (kSmmuTlbGstatus) & 1u) == 0u) {
      return;
    }
    IODelay (1);
  }
}

void
GpuSmmu::tlbSyncCb (uint32_t cb)
{
  wr32 (cbOff (cb, kCbTlbSync), 0u);
  for (uint32_t i = 0; i < 10000u; i++) {
    if ((rd32 (cbOff (cb, kCbTlbStatus)) & 1u) == 0u) {
      return;
    }
    IODelay (1);
  }
}

bool
GpuSmmu::init (uint64_t physAddr, uint64_t size)
{
  cleanup ();

  if ((physAddr == 0ULL) || (size < 0x10000u)) {
    return false;
  }

  mLock = IOLockAlloc ();
  if (mLock == nullptr) {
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

  uint32_t idr0 = rd32 (kSmmuIdr0);
  uint32_t idr1 = rd32 (kSmmuIdr1);
  uint32_t idr2 = rd32 (kSmmuIdr2);
  if ((idr0 == 0xFFFFFFFFu) || (idr1 == 0xFFFFFFFFu)) {
    IOLog ("AcQcomAdreno: gpu_smmu probe returned 0xFFFFFFFF\n");
    cleanup ();
    return false;
  }

  mPageSize            = ((idr1 & (1u << 31)) != 0u) ? 0x10000u : 0x1000u;
  uint32_t numPageNdxb = (idr1 >> 28) & 0x7u;
  mNumPages            = 1u << (numPageNdxb + 1u);
  mNumSmr              = idr0 & 0xFFu;
  mNumCb               = idr1 & 0xFFu;

  uint32_t cr0 = rd32 (kSmmuCr0);
  IOLog (
    "AcQcomAdreno: gpu_smmu at 0x%llx cr0=0x%08x idr0=0x%08x idr1=0x%08x idr2=0x%08x pgSz=0x%x numPg=%u smr=%u cb=%u\n",
    (unsigned long long)physAddr, cr0, idr0, idr1, idr2, mPageSize, mNumPages, mNumSmr, mNumCb);

  if ((mNumCb < 2u) || (mNumSmr < 3u)) {
    IOLog ("AcQcomAdreno: gpu_smmu insufficient CB/SMR count\n");
    cleanup ();
    return false;
  }

  // Clear global faults and ensure translation is active (CLIENTPD=0, no stall/fault IRQ storm).
  wr32 (kSmmuGfsr, 0xFFFFFFFFu);
  uint32_t newCr0 = cr0;
  newCr0 &= ~(kCr0ClientPd | kCr0Gfie | kCr0Gcfgfie | kCr0Usfcfg);
  newCr0 |= (kCr0Gfre | kCr0Gcfgfre | kCr0Smcfcfg);
  wr32 (kSmmuCr0, newCr0);
  __asm__ volatile ("dsb sy" ::: "memory");

  // Clear stale SMRs so GPU/GMU StreamIDs bind cleanly.
  for (uint32_t i = 0; i < mNumSmr; i++) {
    wr32 (kSmmuSmrBase + i * 4u, 0u);
    wr32 (kSmmuS2crBase + i * 4u, 0u);
  }
  __asm__ volatile ("dsb sy" ::: "memory");

  // Initialize GPU Context Bank (prefer CB 0 for TrustZone SMMU aperture compatibility).
  if (!initDomain (mGpuDomain, 0, -1)) {
    IOLog ("AcQcomAdreno: gpu_smmu failed to init GPU domain\n");
    cleanup ();
    return false;
  }

  // Initialize GMU Context Bank (prefer CB 1).
  if (!initDomain (mGmuDomain, 1, mGpuDomain.cbIndex)) {
    IOLog ("AcQcomAdreno: gpu_smmu failed to init GMU domain\n");
    cleanup ();
    return false;
  }

  // Bind GPU SIDs 0 and 1 (mask 0x0c00) to GPU CB, and GMU SID 5 (mask 0x0c00) to GMU CB.
  if (!bindStreamId (kGpuSid0, kGpuSmmuSidMask, (uint32_t)mGpuDomain.cbIndex) ||
      !bindStreamId (kGpuSid1, kGpuSmmuSidMask, (uint32_t)mGpuDomain.cbIndex) ||
      !bindStreamId (kGmuSid, kGpuSmmuSidMask, (uint32_t)mGmuDomain.cbIndex)) {
    IOLog ("AcQcomAdreno: gpu_smmu failed to bind StreamIDs\n");
    cleanup ();
    return false;
  }

  wr32 (kSmmuTlbiAllNsnh, 0u);
  tlbSyncGlobal ();

  IOLog ("AcQcomAdreno: gpu_smmu ready (gpuCb=%d, gmuCb=%d, cr0=0x%08x)\n", mGpuDomain.cbIndex, mGmuDomain.cbIndex,
         rd32 (kSmmuCr0));
  return true;
}

bool
GpuSmmu::initDomain (Domain &dom, int32_t preferredCb, int32_t excludeCb)
{
  int32_t chosenCb = -1;

  auto tryCb = [&] (uint32_t cb) -> bool {
    if ((int32_t)cb == excludeCb) {
      return false;
    }
    if ((cbOff (cb, kCbTlbStatus) + 4u) > mSize) {
      return false;
    }
    uint32_t orig = rd32 (cbOff (cb, kCbMair0));
    wr32 (cbOff (cb, kCbMair0), 0x0000FF44u);
    __asm__ volatile ("dsb sy" ::: "memory");
    bool writable = (rd32 (cbOff (cb, kCbMair0)) == 0x0000FF44u);
    wr32 (cbOff (cb, kCbMair0), orig);
    return writable;
  };

  if ((preferredCb >= 0) && ((uint32_t)preferredCb < mNumCb) && tryCb ((uint32_t)preferredCb)) {
    chosenCb = preferredCb;
  } else {
    for (uint32_t cb = 0; cb < mNumCb; cb++) {
      if (tryCb (cb)) {
        chosenCb = (int32_t)cb;
        break;
      }
    }
  }

  if (chosenCb < 0) {
    return false;
  }

  dom.l1Desc = AllocPageTable (&dom.l1Va, &dom.l1Phys);
  if (dom.l1Desc == nullptr) {
    return false;
  }

  // Pre-allocate L2 tables for L1[0] (0..1 GiB) and L1[1] (1..2 GiB).
  for (uint32_t i = 0; i < 2u; i++) {
    dom.l2Desc[i] = AllocPageTable (&dom.l2Va[i], &dom.l2Phys[i]);
    if (dom.l2Desc[i] == nullptr) {
      freeDomain (dom);
      return false;
    }
    dom.l1Va[i] = (dom.l2Phys[i] & ~0xFFFULL) | 3ULL;
  }
  CleanVa ((uint64_t)(uintptr_t)dom.l1Va, 4096u);

  uint32_t cb   = (uint32_t)chosenCb;
  uint32_t idr2 = rd32 (kSmmuIdr2);
  uint32_t oas  = (idr2 >> 4) & 0x7u;
  if (oas > 5u) {
    oas = 5u;
  }

  wr32 (gr1Off (kSmmuCba2rBase + cb * 4u), kCba2rVa64);
  wr32 (gr1Off (kSmmuCbarBase + cb * 4u), kCbarTypeS1 | ((cb + 1u) & 0xFFu));

  wr32 (cbOff (cb, kCbSctlr), 0u);
  wr32 (cbOff (cb, kCbFsr), 0xFFFFFFFFu);
  wr32 (cbOff (cb, kCbTcr2), (7u << 15) | (oas << 0));
  // 39-bit VA (T0SZ=25), WB-WA table walk, Inner Shareable, 4 KiB granule, EPD1=1.
  uint32_t tcr = 25u | (1u << 8) | (1u << 10) | (3u << 12) | (0u << 14) | (1u << 23);
  wr32 (cbOff (cb, kCbTcr), tcr);
  // Attr0 = 0x44 (Normal Non-Cacheable), Attr1 = 0xFF (Normal WB-WA).
  wr32 (cbOff (cb, kCbMair0), 0x0000FF44u);
  wr32 (cbOff (cb, kCbMair1), 0x00000000u);
  wr64 (cbOff (cb, kCbTtbr0), dom.l1Phys);

  __asm__ volatile ("dsb sy" ::: "memory");
  wr32 (cbOff (cb, kCbTlbiAll), 0u);
  tlbSyncCb (cb);

  wr32 (cbOff (cb, kCbSctlr), kCbSctlrM | kCbSctlrTre | kCbSctlrAfe);
  __asm__ volatile ("dsb sy; isb" ::: "memory");

  dom.cbIndex = chosenCb;
  return true;
}

void
GpuSmmu::freeDomain (Domain &dom)
{
  if ((mBase != nullptr) && (dom.cbIndex >= 0)) {
    wr32 (cbOff ((uint32_t)dom.cbIndex, kCbSctlr), 0u);
  }
  for (uint32_t i = 0; i < dom.l3Count; i++) {
    if (dom.l3Descs[i] != nullptr) {
      dom.l3Descs[i]->release ();
      dom.l3Descs[i] = nullptr;
    }
    dom.l3Va[i]  = nullptr;
    dom.l3Key[i] = 0;
  }
  memset (dom.l3ByKey, 0, sizeof (dom.l3ByKey));
  dom.l3Count = 0;
  for (uint32_t i = 0; i < 2u; i++) {
    if (dom.l2Desc[i] != nullptr) {
      dom.l2Desc[i]->release ();
      dom.l2Desc[i] = nullptr;
    }
    dom.l2Va[i]   = nullptr;
    dom.l2Phys[i] = 0;
  }
  if (dom.l1Desc != nullptr) {
    dom.l1Desc->release ();
    dom.l1Desc = nullptr;
  }
  dom.l1Va    = nullptr;
  dom.l1Phys  = 0;
  dom.cbIndex = -1;
}

bool
GpuSmmu::bindStreamId (uint16_t sid, uint16_t mask, uint32_t cb)
{
  for (uint32_t i = 0; i < mNumSmr; i++) {
    uint32_t smr = rd32 (kSmmuSmrBase + i * 4u);
    if ((smr & kSmrValid) == 0u) {
      uint32_t newSmr  = kSmrValid | (((uint32_t)mask & 0x7FFFu) << 16) | ((uint32_t)sid & 0x7FFFu);
      uint32_t newS2cr = (0u << 16) | (cb & 0xFFu); // Translation, PRIVCFG=0 (preserve incoming)
      wr32 (kSmmuS2crBase + i * 4u, newS2cr);
      wr32 (kSmmuSmrBase + i * 4u, newSmr);
      __asm__ volatile ("dsb sy" ::: "memory");
      return true;
    }
  }
  return false;
}

bool
GpuSmmu::mapDomainBuffer (Domain &dom, IOMemoryDescriptor *mem, uint64_t iova, uint64_t size, bool cached,
                          bool privileged)
{
  if ((mBase == nullptr) || (dom.cbIndex < 0) || (mem == nullptr) || (size == 0ULL) || ((iova & 0xFFFULL) != 0ULL)) {
    return false;
  }

  uint64_t endIova = iova + ((size + 0xFFFULL) & ~0xFFFULL);
  if (endIova > 0x80000000ULL) {
    IOLog ("AcQcomAdreno: gpu_smmu IOVA 0x%llx+0x%llx exceeds 2 GiB table limit\n", (unsigned long long)iova,
           (unsigned long long)size);
    return false;
  }

  // AttrIdx: 0 = Normal-NC (0x44), 1 = Normal WB-WA (0xFF); AF=1.
  // AP[2:1]: 0b00 (privileged RWX, required for GMU ICACHE / GPU SQE execution on ARMv8),
  //          0b01 (EL1+EL0 RW; ARMv8 implicitly treats EL0-writable pages as PXN).
  uint64_t attrIdx = cached ? 1ULL : 0ULL;
  uint64_t sh      = cached ? 3ULL : 2ULL; // Inner Shareable for WB-WA, Outer Shareable for NC
  uint64_t apBits  = privileged ? 0ULL : (1ULL << 6);
  uint64_t pteAttr = (1ULL << 10) | (sh << 8) | apBits | (attrIdx << 2) | 3ULL;

  uint64_t dirtyKeys[16] = {};
  uint32_t numPages      = (uint32_t)((endIova - iova) >> 12);
  for (uint32_t p = 0; p < numPages; p++) {
    uint64_t    curIova = iova + ((uint64_t)p << 12);
    IOByteCount segLen  = 0;
    uint64_t    pa = (uint64_t)mem->getPhysicalSegment ((IOByteCount)((uint64_t)p << 12), &segLen, kIOMemoryMapperNone);
    if ((pa == 0ULL) || (segLen == 0u)) {
      IOLog ("AcQcomAdreno: gpu_smmu getPhysicalSegment failed at off=0x%llx\n",
             (unsigned long long)((uint64_t)p << 12));
      return false;
    }

    uint32_t l1Idx = (uint32_t)((curIova >> 30) & 0x1u);
    uint32_t l2Idx = (uint32_t)((curIova >> 21) & 0x1FFu);
    uint32_t l3Idx = (uint32_t)((curIova >> 12) & 0x1FFu);
    uint32_t key   = (l1Idx << 9) | l2Idx;

    uint64_t *l3Va = dom.l3ByKey[key];
    if (l3Va == nullptr) {
      if (dom.l3Count >= kMaxL3Tables) {
        IOLog ("AcQcomAdreno: gpu_smmu L3 table pool exhausted\n");
        return false;
      }
      uint64_t                  l3Phys = 0;
      IOBufferMemoryDescriptor *l3Desc = AllocPageTable (&l3Va, &l3Phys);
      if (l3Desc == nullptr) {
        return false;
      }
      uint32_t slot          = dom.l3Count++;
      dom.l3Descs[slot]      = l3Desc;
      dom.l3Va[slot]         = l3Va;
      dom.l3Key[slot]        = key;
      dom.l3ByKey[key]       = l3Va;
      dom.l2Va[l1Idx][l2Idx] = (l3Phys & ~0xFFFULL) | 3ULL;
      CleanVa ((uint64_t)(uintptr_t)&dom.l2Va[l1Idx][l2Idx], sizeof (uint64_t));
    }

    l3Va[l3Idx] = (pa & ~0xFFFULL) | pteAttr;
    dirtyKeys[key >> 6] |= (1ULL << (key & 63u));
  }

  for (uint32_t w = 0; w < 16u; w++) {
    uint64_t mask = dirtyKeys[w];
    while (mask != 0ULL) {
      uint32_t bit = (uint32_t)__builtin_ctzll (mask);
      uint32_t key = (w << 6) | bit;
      if (dom.l3ByKey[key] != nullptr) {
        CleanVa ((uint64_t)(uintptr_t)dom.l3ByKey[key], 4096u);
      }
      mask &= (mask - 1ULL);
    }
  }
  wr32 (cbOff ((uint32_t)dom.cbIndex, kCbTlbiAll), 0u);
  tlbSyncCb ((uint32_t)dom.cbIndex);
  return true;
}

uint64_t
GpuSmmu::allocGpuIova (uint64_t size)
{
  if ((size == 0ULL) || (mLock == nullptr)) {
    return 0ULL;
  }

  uint64_t alignedSize = (size + 0xFFFULL) & ~0xFFFULL;
  IOLockLock (mLock);

  if (mRegionCount >= kMaxIovaAllocs) {
    IOLockUnlock (mLock);
    return 0ULL;
  }

  // Keep regions sorted by base address and find the first gap >= alignedSize.
  uint64_t candidate = kDynIovaBase;
  uint32_t insertIdx = mRegionCount;
  for (uint32_t i = 0; i < mRegionCount; i++) {
    if ((candidate + alignedSize) <= mRegions[i].base) {
      insertIdx = i;
      break;
    }
    uint64_t regionEnd = mRegions[i].base + mRegions[i].size;
    if (regionEnd > candidate) {
      candidate = regionEnd;
    }
  }

  if ((candidate + alignedSize) > kDynIovaLimit) {
    IOLockUnlock (mLock);
    return 0ULL;
  }

  for (uint32_t i = mRegionCount; i > insertIdx; i--) {
    mRegions[i] = mRegions[i - 1u];
  }
  mRegions[insertIdx].base = candidate;
  mRegions[insertIdx].size = alignedSize;
  mRegionCount++;

  IOLockUnlock (mLock);
  return candidate;
}

void
GpuSmmu::freeGpuIova (uint64_t iova, uint64_t size)
{
  if ((iova == 0ULL) || (mLock == nullptr)) {
    return;
  }

  uint64_t alignedSize = (size + 0xFFFULL) & ~0xFFFULL;
  IOLockLock (mLock);
  for (uint32_t i = 0; i < mRegionCount; i++) {
    if ((mRegions[i].base == iova) && ((alignedSize == 0ULL) || (mRegions[i].size == alignedSize))) {
      for (uint32_t j = i; (j + 1u) < mRegionCount; j++) {
        mRegions[j] = mRegions[j + 1u];
      }
      mRegionCount--;
      break;
    }
  }
  IOLockUnlock (mLock);
}

bool
GpuSmmu::mapGpuBuffer (IOMemoryDescriptor *mem, uint64_t iova, uint64_t size, bool cached, bool privileged)
{
  if (mLock != nullptr) {
    IOLockLock (mLock);
  }
  bool ok = mapDomainBuffer (mGpuDomain, mem, iova, size, cached, privileged);
  if (mLock != nullptr) {
    IOLockUnlock (mLock);
  }
  return ok;
}

void
GpuSmmu::unmapGpuBuffer (uint64_t iova, uint64_t size)
{
  if ((mBase == nullptr) || (mGpuDomain.cbIndex < 0) || (size == 0ULL) || ((iova & 0xFFFULL) != 0ULL)) {
    return;
  }

  if (mLock != nullptr) {
    IOLockLock (mLock);
  }

  uint64_t dirtyKeys[16] = {};
  uint64_t endIova       = iova + ((size + 0xFFFULL) & ~0xFFFULL);
  uint32_t numPages      = (uint32_t)((endIova - iova) >> 12);
  for (uint32_t p = 0; p < numPages; p++) {
    uint64_t curIova = iova + ((uint64_t)p << 12);
    uint32_t l1Idx   = (uint32_t)((curIova >> 30) & 0x1u);
    uint32_t l2Idx   = (uint32_t)((curIova >> 21) & 0x1FFu);
    uint32_t l3Idx   = (uint32_t)((curIova >> 12) & 0x1FFu);
    uint32_t key     = (l1Idx << 9) | l2Idx;

    uint64_t *l3Va = mGpuDomain.l3ByKey[key];
    if (l3Va != nullptr) {
      l3Va[l3Idx] = 0ULL;
      dirtyKeys[key >> 6] |= (1ULL << (key & 63u));
    }
  }

  for (uint32_t w = 0; w < 16u; w++) {
    uint64_t mask = dirtyKeys[w];
    while (mask != 0ULL) {
      uint32_t bit = (uint32_t)__builtin_ctzll (mask);
      uint32_t key = (w << 6) | bit;
      if (mGpuDomain.l3ByKey[key] != nullptr) {
        CleanVa ((uint64_t)(uintptr_t)mGpuDomain.l3ByKey[key], 4096u);
      }
      mask &= (mask - 1ULL);
    }
  }

  wr32 (cbOff ((uint32_t)mGpuDomain.cbIndex, kCbTlbiAll), 0u);
  tlbSyncCb ((uint32_t)mGpuDomain.cbIndex);

  if (mLock != nullptr) {
    IOLockUnlock (mLock);
  }
}

bool
GpuSmmu::mapGmuBuffer (IOMemoryDescriptor *mem, uint64_t iova, uint64_t size, bool cached, bool privileged)
{
  if (mLock != nullptr) {
    IOLockLock (mLock);
  }
  bool ok = mapDomainBuffer (mGmuDomain, mem, iova, size, cached, privileged);
  if (mLock != nullptr) {
    IOLockUnlock (mLock);
  }
  return ok;
}

void
GpuSmmu::dumpFaults (const char *tag) const
{
  if (mBase == nullptr) {
    return;
  }

  uint32_t gfsr    = rd32 (kSmmuGfsr);
  uint32_t gfsynr0 = rd32 (kSmmuGfsynr0);
  uint32_t gfsynr1 = rd32 (kSmmuGfsynr1);
  IOLog ("AcQcomAdreno: gpu_smmu[%s] GFSR=0x%08x GFSYNR0=0x%08x GFSYNR1=0x%08x\n", tag, gfsr, gfsynr0, gfsynr1);

  auto dumpCb = [&] (const char *name, int32_t cb) {
    if (cb < 0) {
      return;
    }
    uint32_t fsr    = rd32 (cbOff ((uint32_t)cb, kCbFsr));
    uint64_t farLo  = rd32 (cbOff ((uint32_t)cb, kCbFar));
    uint64_t farHi  = rd32 (cbOff ((uint32_t)cb, kCbFar + 4u));
    uint32_t fsynr0 = rd32 (cbOff ((uint32_t)cb, kCbFsynr0));
    IOLog ("AcQcomAdreno: gpu_smmu[%s] %s(CB%d) FSR=0x%08x FAR=0x%llx FSYNR0=0x%08x\n", tag, name, cb, fsr,
           (unsigned long long)((farHi << 32) | farLo), fsynr0);
  };

  dumpCb ("GPU", mGpuDomain.cbIndex);
  dumpCb ("GMU", mGmuDomain.cbIndex);
}

void
GpuSmmu::clearGpuFaults ()
{
  if (mBase == nullptr) {
    return;
  }
  uint32_t gfsr = rd32 (kSmmuGfsr);
  if (gfsr != 0u) {
    wr32 (kSmmuGfsr, gfsr);
  }
  if (mGpuDomain.cbIndex >= 0) {
    uint32_t cb  = static_cast<uint32_t> (mGpuDomain.cbIndex);
    uint32_t fsr = rd32 (cbOff (cb, kCbFsr));
    if (fsr != 0u) {
      wr32 (cbOff (cb, kCbFsr), fsr);
      if ((fsr & (1u << 30)) != 0u) {
        // Terminate any stalled transaction (ARM_SMMU_CB_RESUME = 0x08, TNR=1).
        wr32 (cbOff (cb, 0x08u), 1u);
      }
    }
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

void
GpuSmmu::cleanup ()
{
  freeDomain (mGmuDomain);
  freeDomain (mGpuDomain);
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
  mRegionCount = 0;
  if (mLock != nullptr) {
    IOLockFree (mLock);
    mLock = nullptr;
  }
}

} // namespace Adreno
