/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * Based on Linux drivers/soc/qcom/cmd-db.c and drivers/gpu/drm/msm/adreno/a6xx_gmu.c:
 *   Copyright (c) 2016-2019, The Linux Foundation. All rights reserved.
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "AdrenoRegs.h"

#include <libkern/OSByteOrder.h>
#include <string.h>

namespace Adreno {

namespace {

static constexpr uint32_t kMaxRscId      = 8u;
static const uint8_t      kCmdDbMagic[4] = {0xDBu, 0x30u, 0x03u, 0x0Cu};

struct __attribute__ ((packed)) CmdDbRscHdr {
  uint16_t slvId;
  uint16_t headerOffset;
  uint16_t dataOffset;
  uint16_t cnt;
  uint16_t version;
  uint16_t reserved[3];
};

struct __attribute__ ((packed)) CmdDbHeader {
  uint32_t    version;
  uint8_t     magic[4];
  CmdDbRscHdr header[kMaxRscId];
  uint32_t    checkSum;
  uint32_t    reserved;
  uint8_t     data[];
};

struct __attribute__ ((packed)) CmdDbEntryHeader {
  uint8_t  id[8];
  uint32_t priority[2];
  uint32_t addr;
  uint16_t len;
  uint16_t offset;
};

static bool
MatchCmdDbId (const uint8_t entryId[8], const char *id)
{
  uint8_t key[8] = {};
  size_t  len    = strlen (id);
  if (len > 8u) {
    len = 8u;
  }
  memcpy (key, id, len);
  return memcmp (entryId, key, 8u) == 0;
}

static bool
FindEntry (const uint8_t *base, uint64_t totalSize, const char *id, CmdDbRscHdr *outRsc, CmdDbEntryHeader *outEnt)
{
  if ((base == nullptr) || (totalSize < sizeof (CmdDbHeader)) || (id == nullptr)) {
    return false;
  }

  const CmdDbHeader *hdr = reinterpret_cast<const CmdDbHeader *> (base);
  for (uint32_t i = 0; i < kMaxRscId; i++) {
    const CmdDbRscHdr &rsc = hdr->header[i];
    if (rsc.slvId == 0u) {
      break;
    }

    uint64_t entOff = sizeof (CmdDbHeader) + rsc.headerOffset;
    uint64_t entEnd = entOff + (uint64_t)rsc.cnt * sizeof (CmdDbEntryHeader);
    if (entEnd > totalSize) {
      continue;
    }

    const CmdDbEntryHeader *ents = reinterpret_cast<const CmdDbEntryHeader *> (base + entOff);
    for (uint32_t j = 0; j < rsc.cnt; j++) {
      if (MatchCmdDbId (ents[j].id, id)) {
        *outRsc = rsc;
        *outEnt = ents[j];
        return true;
      }
    }
  }

  return false;
}

} // namespace

bool
CmdDb::init (uint64_t physAddr, uint64_t size)
{
  cleanup ();

  if ((physAddr == 0ULL) || (size < sizeof (CmdDbHeader)) || (size > 0x100000ULL)) {
    IOLog ("AcQcomAdreno: cmd_db invalid range phys=0x%llx size=0x%llx\n", (unsigned long long)physAddr,
           (unsigned long long)size);
    return false;
  }

  IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress (physAddr, size, kIODirectionIn);
  if (desc == nullptr) {
    IOLog ("AcQcomAdreno: cmd_db descriptor alloc failed\n");
    return false;
  }

  IOMemoryMap *map = desc->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
  if (map == nullptr) {
    IOLog ("AcQcomAdreno: cmd_db map failed\n");
    desc->release ();
    return false;
  }

  // Copy cmd_db into normal kernel RAM via strictly 32-bit aligned MMIO loads so
  // subsequent packed-struct/memcmp accesses never trigger ARM64 alignment faults.
  uint8_t *copyBuf = reinterpret_cast<uint8_t *> (IOMalloc ((vm_size_t)size));
  if (copyBuf == nullptr) {
    IOLog ("AcQcomAdreno: cmd_db shadow buffer alloc failed (size=0x%llx)\n", (unsigned long long)size);
    map->release ();
    desc->release ();
    return false;
  }

  const volatile uint32_t *src32 = reinterpret_cast<const volatile uint32_t *> (map->getVirtualAddress ());
  uint32_t                *dst32 = reinterpret_cast<uint32_t *> (copyBuf);
  uint64_t                 words = size >> 2;
  for (uint64_t i = 0; i < words; i++) {
    dst32[i] = src32[i];
  }
  const volatile uint8_t *src8 = reinterpret_cast<const volatile uint8_t *> (map->getVirtualAddress ());
  for (uint64_t i = words << 2; i < size; i++) {
    copyBuf[i] = src8[i];
  }

  map->release ();
  desc->release ();

  mBuf  = copyBuf;
  mSize = size;

  const CmdDbHeader *hdr = reinterpret_cast<const CmdDbHeader *> (mBuf);
  if (memcmp (hdr->magic, kCmdDbMagic, 4u) != 0) {
    IOLog ("AcQcomAdreno: cmd_db bad magic %02x %02x %02x %02x (expected db 30 03 0c)\n", hdr->magic[0], hdr->magic[1],
           hdr->magic[2], hdr->magic[3]);
    cleanup ();
    return false;
  }

  uint32_t gfxAddr  = readAddr ("gfx.lvl");
  uint32_t mxAddr   = readAddr ("mx.lvl");
  uint32_t cxAddr   = readAddr ("cx.lvl");
  uint32_t gmxcAddr = readAddr ("gmxc.lvl");
  IOLog ("AcQcomAdreno: cmd_db ready at 0x%llx (version=0x%x, gfx=0x%x, mx=0x%x, cx=0x%x, gmxc=0x%x)\n",
         (unsigned long long)physAddr, hdr->version, gfxAddr, mxAddr, cxAddr, gmxcAddr);
  if (gfxAddr == 0u) {
    for (uint32_t i = 0; i < kMaxRscId; i++) {
      const CmdDbRscHdr &rsc = hdr->header[i];
      if (rsc.slvId != 0u) {
        IOLog ("AcQcomAdreno: cmd_db rsc[%u] slv=%u hdrOff=0x%x dataOff=0x%x cnt=%u\n", i, rsc.slvId, rsc.headerOffset,
               rsc.dataOffset, rsc.cnt);
      }
    }
  }
  return true;
}

void
CmdDb::cleanup ()
{
  if (mBuf != nullptr) {
    IOFree (mBuf, (vm_size_t)mSize);
    mBuf = nullptr;
  }
  mSize = 0;
}

uint32_t
CmdDb::readAddr (const char *id) const
{
  CmdDbRscHdr      rsc = {};
  CmdDbEntryHeader ent = {};
  if (!FindEntry (mBuf, mSize, id, &rsc, &ent)) {
    return 0u;
  }
  return ent.addr;
}

bool
CmdDb::readAuxData (const char *id, const uint8_t **outData, uint32_t *outLen) const
{
  CmdDbRscHdr      rsc = {};
  CmdDbEntryHeader ent = {};
  if (!FindEntry (mBuf, mSize, id, &rsc, &ent)) {
    return false;
  }

  uint64_t off = sizeof (CmdDbHeader) + rsc.dataOffset + ent.offset;
  if ((ent.len == 0u) || ((off + ent.len) > mSize)) {
    return false;
  }

  if (outData != nullptr) {
    *outData = mBuf + off;
  }
  if (outLen != nullptr) {
    *outLen = ent.len;
  }
  return true;
}

bool
CmdDb::buildArcVotes (const uint32_t *oppLevels, uint32_t count, const char *priId, const char *secId,
                      uint32_t *outVotes) const
{
  const uint8_t *priBytes = nullptr;
  const uint8_t *secBytes = nullptr;
  uint32_t       priLen   = 0;
  uint32_t       secLen   = 0;

  if (!readAuxData (priId, &priBytes, &priLen) || !readAuxData (secId, &secBytes, &secLen)) {
    IOLog ("AcQcomAdreno: cmd_db missing ARC aux data pri=%s sec=%s\n", priId, secId);
    return false;
  }

  const uint16_t *pri      = reinterpret_cast<const uint16_t *> (priBytes);
  const uint16_t *sec      = reinterpret_cast<const uint16_t *> (secBytes);
  uint32_t        priCount = priLen >> 1;
  uint32_t        secCount = secLen >> 1;

  while ((priCount > 0u) && (pri[priCount - 1u] == 0u)) {
    priCount--;
  }
  while ((secCount > 0u) && (sec[secCount - 1u] == 0u)) {
    secCount--;
  }

  if ((priCount == 0u) || (secCount == 0u)) {
    IOLog ("AcQcomAdreno: cmd_db empty ARC table pri=%s(%u) sec=%s(%u)\n", priId, priCount, secId, secCount);
    return false;
  }

  for (uint32_t i = 0; i < count; i++) {
    uint32_t level  = oppLevels[i];
    int32_t  pindex = -1;
    for (uint32_t j = 0; j < priCount; j++) {
      if (pri[j] >= level) {
        pindex = (int32_t)j;
        break;
      }
    }
    if (pindex < 0) {
      // Clamp to highest available ARC corner instead of aborting bringup.
      pindex = (int32_t)(priCount - 1u);
    }

    uint32_t sindex = secCount - 1u;
    for (uint32_t j = 0; j < secCount; j++) {
      if (sec[j] >= pri[pindex]) {
        sindex = j;
        break;
      }
    }

    outVotes[i] = (((uint32_t)pri[pindex] & 0xFFFFu) << 16) | ((sindex & 0xFFu) << 8) | ((uint32_t)pindex & 0xFFu);
  }

  return true;
}

} // namespace Adreno
