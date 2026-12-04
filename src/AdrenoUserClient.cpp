/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "AdrenoDriver.h"

#include <IOKit/IOLib.h>
#include <libkern/c++/OSDictionary.h>
#include <string.h>
#include <sys/proc.h>

// Minimal forward declarations matching exported symbols in com.apple.iokit.IOSurface.
class IOSurface : public OSObject {
public:
  IOMemoryDescriptor *getMemoryDescriptor () const;
  size_t              getAllocSize () const;
  uint32_t            getWidth () const;
  uint32_t            getHeight () const;
  uint32_t            getBytesPerRow () const;
  uint32_t            getPixelFormat () const;
};

class IOSurfaceRoot : public IOService {
public:
  IOSurface *lookupSurface (unsigned int surfaceID, task_t task);
};

namespace {

static constexpr uint64_t kMaxAllocBytes = 256ULL * 1024ULL * 1024ULL;

static IOSurfaceRoot *
FindIOSurfaceRoot ()
{
  OSDictionary *matching = IOService::serviceMatching ("IOSurfaceRoot");
  if (matching == nullptr) {
    return nullptr;
  }
  IOService *svc = IOService::waitForMatchingService (matching, 1000000000ULL);
  matching->release ();
  return static_cast<IOSurfaceRoot *> (svc);
}

} // namespace

OSDefineMetaClassAndStructors (IOAccelQcomAdrenoUserClient, IOUserClient)

  bool IOAccelQcomAdrenoUserClient::initWithTask (task_t owningTask, void *securityToken, UInt32 type,
                                                  OSDictionary *properties)
{
  (void)securityToken;
  (void)type;
  if (!IOUserClient::initWithTask (owningTask, securityToken, type, properties)) {
    return false;
  }
  mOwningTask = owningTask;
  mLock       = IOLockAlloc ();
  if (mLock == nullptr) {
    return false;
  }
  mBuffers = static_cast<ClientBuffer *> (IOMallocData (kMaxClientBuffers * sizeof (ClientBuffer)));
  if (mBuffers == nullptr) {
    IOLockFree (mLock);
    mLock = nullptr;
    return false;
  }
  memset (mBuffers, 0, kMaxClientBuffers * sizeof (ClientBuffer));
  return true;
}

bool
IOAccelQcomAdrenoUserClient::start (IOService *provider)
{
  if (!IOUserClient::start (provider)) {
    return false;
  }
  mProvider = OSDynamicCast (AcQcomAdreno, provider);
  if (mProvider == nullptr) {
    return false;
  }
  char pname[32] = {};
  proc_selfname (pname, sizeof (pname));
  IOLog ("IOAccelQcomAdrenoUserClient: opened by pid=%d (%s)\n", proc_selfpid (), pname);
  return true;
}

void
IOAccelQcomAdrenoUserClient::releaseBufferSlotLocked (ClientBuffer &buf)
{
  if (!buf.inUse) {
    return;
  }
  if (buf.userMap != nullptr) {
    buf.userMap->release ();
    buf.userMap = nullptr;
  }
  if ((mProvider != nullptr) && (buf.gpuIova != 0ULL) && (buf.size != 0ULL)) {
    mProvider->smmu ()->unmapGpuBuffer (buf.gpuIova, buf.size);
    mProvider->smmu ()->freeGpuIova (buf.gpuIova, buf.size);
  }
  if (buf.desc != nullptr) {
    if (buf.ownsPrepare) {
      buf.desc->complete (kIODirectionInOut);
    }
    buf.desc->release ();
    buf.desc = nullptr;
  }
  if (buf.surfaceRef != nullptr) {
    buf.surfaceRef->release ();
    buf.surfaceRef = nullptr;
  }
  buf.inUse       = false;
  buf.handle      = 0;
  buf.gpuIova     = 0;
  buf.size        = 0;
  buf.cpuAddr     = 0;
  buf.cached      = true;
  buf.ownsPrepare = false;
}

void
IOAccelQcomAdrenoUserClient::releaseAllBuffers ()
{
  if ((mLock == nullptr) || (mBuffers == nullptr)) {
    return;
  }
  IOLockLock (mLock);
  for (uint32_t i = 0; i < kMaxClientBuffers; i++) {
    releaseBufferSlotLocked (mBuffers[i]);
  }
  IOLockUnlock (mLock);
}

IOReturn
IOAccelQcomAdrenoUserClient::clientClose ()
{
  releaseAllBuffers ();
  if (!isInactive ()) {
    terminate ();
  }
  return kIOReturnSuccess;
}

void
IOAccelQcomAdrenoUserClient::stop (IOService *provider)
{
  releaseAllBuffers ();
  mProvider = nullptr;
  IOUserClient::stop (provider);
}

void
IOAccelQcomAdrenoUserClient::free ()
{
  releaseAllBuffers ();
  if (mBuffers != nullptr) {
    IOFreeData (mBuffers, kMaxClientBuffers * sizeof (ClientBuffer));
    mBuffers = nullptr;
  }
  if (mLock != nullptr) {
    IOLockFree (mLock);
    mLock = nullptr;
  }
  IOUserClient::free ();
}

bool
IOAccelQcomAdrenoUserClient::validateIovaRangeLocked (uint64_t iova, uint64_t bytes) const
{
  if ((mBuffers == nullptr) || (iova == 0ULL) || (bytes == 0ULL) || ((iova + bytes) < iova)) {
    return false;
  }
  for (uint32_t i = 0; i < kMaxClientBuffers; i++) {
    const ClientBuffer &b = mBuffers[i];
    if (!b.inUse) {
      continue;
    }
    if ((iova >= b.gpuIova) && ((iova + bytes) <= (b.gpuIova + b.size))) {
      return true;
    }
  }
  return false;
}

IOReturn
IOAccelQcomAdrenoUserClient::methodGetInfo (IOExternalMethodArguments *args)
{
  if ((args->structureOutput == nullptr) || (args->structureOutputSize < sizeof (AcAdrenoDeviceInfo))) {
    return kIOReturnBadArgument;
  }
  AcAdrenoDeviceInfo info = {};
  mProvider->getDeviceInfo (&info);
  memcpy (args->structureOutput, &info, sizeof (info));
  args->structureOutputSize = sizeof (info);
  return kIOReturnSuccess;
}

IOReturn
IOAccelQcomAdrenoUserClient::methodAllocBuffer (IOExternalMethodArguments *args)
{
  if ((args->structureInput == nullptr) || (args->structureInputSize < sizeof (AcAdrenoAllocReq)) ||
      (args->structureOutput == nullptr) || (args->structureOutputSize < sizeof (AcAdrenoAllocResp))) {
    return kIOReturnBadArgument;
  }
  if (!mProvider->isHwReady ()) {
    return kIOReturnNotReady;
  }

  const AcAdrenoAllocReq *req = reinterpret_cast<const AcAdrenoAllocReq *> (args->structureInput);
  // ARM64 macOS uses 16 KiB VM pages; sub-page allocations come from kernel_object
  // and XNU rejects mapping them into userspace tasks.
  uint64_t alignedSize = (req->size + 0x3FFFULL) & ~0x3FFFULL;
  if ((alignedSize == 0ULL) || (alignedSize > kMaxAllocBytes)) {
    return kIOReturnBadArgument;
  }

  IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, alignedSize, 16384u);
  if (desc == nullptr) {
    return kIOReturnNoMemory;
  }
  if (desc->prepare () != kIOReturnSuccess) {
    desc->release ();
    return kIOReturnVMError;
  }

  void *kernVa = desc->getBytesNoCopy ();
  if (kernVa != nullptr) {
    memset (kernVa, 0, alignedSize);
    Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)kernVa, alignedSize);
  }

  bool         uncached = ((req->flags & kAcAdrenoAllocUncached) != 0u);
  IOOptionBits mapOpts  = kIOMapAnywhere | (uncached ? kIOMapWriteCombineCache : kIOMapDefaultCache);
  IOMemoryMap *userMap  = desc->createMappingInTask (mOwningTask, 0, mapOpts);
  if (userMap == nullptr) {
    desc->complete ();
    desc->release ();
    return kIOReturnVMError;
  }

  uint64_t gpuIova = mProvider->smmu ()->allocGpuIova (alignedSize);
  if (gpuIova == 0ULL) {
    char pname[32] = {};
    proc_selfname (pname, sizeof (pname));
    IOLog ("IOAccelQcomAdrenoUserClient: allocBuffer IOVA OOM pid=%d (%s) size=%llu\n", proc_selfpid (), pname,
           (unsigned long long)alignedSize);
    userMap->release ();
    desc->complete ();
    desc->release ();
    return kIOReturnNoSpace;
  }

  // GPU CB0 pages are mapped Non-Cacheable (Attr0=0x44) so GPU sees DRAM coherently after CPU flush.
  if (!mProvider->smmu ()->mapGpuBuffer (desc, gpuIova, alignedSize, false, false)) {
    mProvider->smmu ()->freeGpuIova (gpuIova, alignedSize);
    userMap->release ();
    desc->complete ();
    desc->release ();
    return kIOReturnError;
  }

  IOLockLock (mLock);
  int32_t slot = -1;
  for (uint32_t i = 0; i < kMaxClientBuffers; i++) {
    if (!mBuffers[i].inUse) {
      slot = (int32_t)i;
      break;
    }
  }
  if (slot < 0) {
    IOLockUnlock (mLock);
    char pname[32] = {};
    proc_selfname (pname, sizeof (pname));
    IOLog ("IOAccelQcomAdrenoUserClient: allocBuffer slots full pid=%d (%s) max=%u\n", proc_selfpid (), pname,
           kMaxClientBuffers);
    mProvider->smmu ()->unmapGpuBuffer (gpuIova, alignedSize);
    mProvider->smmu ()->freeGpuIova (gpuIova, alignedSize);
    userMap->release ();
    desc->complete ();
    desc->release ();
    return kIOReturnNoResources;
  }

  uint32_t      handle = mNextHandle++;
  ClientBuffer &buf    = mBuffers[slot];
  buf.inUse            = true;
  buf.handle           = handle;
  buf.desc             = desc;
  buf.surfaceRef       = nullptr;
  buf.userMap          = userMap;
  buf.gpuIova          = gpuIova;
  buf.size             = alignedSize;
  buf.cpuAddr          = (uint64_t)userMap->getAddress ();
  buf.cached           = !uncached;
  buf.ownsPrepare      = true;
  IOLockUnlock (mLock);

  AcAdrenoAllocResp resp = {};
  resp.handle            = handle;
  resp.gpuIova           = gpuIova;
  resp.cpuAddress        = buf.cpuAddr;
  resp.size              = alignedSize;
  memcpy (args->structureOutput, &resp, sizeof (resp));
  args->structureOutputSize = sizeof (resp);
  return kIOReturnSuccess;
}

IOReturn
IOAccelQcomAdrenoUserClient::methodFreeBuffer (IOExternalMethodArguments *args)
{
  if (args->scalarInputCount < 1u) {
    return kIOReturnBadArgument;
  }
  uint32_t handle = (uint32_t)args->scalarInput[0];

  IOLockLock (mLock);
  for (uint32_t i = 0; i < kMaxClientBuffers; i++) {
    if (mBuffers[i].inUse && (mBuffers[i].handle == handle)) {
      releaseBufferSlotLocked (mBuffers[i]);
      IOLockUnlock (mLock);
      return kIOReturnSuccess;
    }
  }
  IOLockUnlock (mLock);
  return kIOReturnNotFound;
}

IOReturn
IOAccelQcomAdrenoUserClient::methodMapIOSurface (IOExternalMethodArguments *args)
{
  if ((args->structureInput == nullptr) || (args->structureInputSize < sizeof (AcAdrenoMapSurfaceReq)) ||
      (args->structureOutput == nullptr) || (args->structureOutputSize < sizeof (AcAdrenoAllocResp))) {
    return kIOReturnBadArgument;
  }
  if (!mProvider->isHwReady ()) {
    return kIOReturnNotReady;
  }

  const AcAdrenoMapSurfaceReq *req  = reinterpret_cast<const AcAdrenoMapSurfaceReq *> (args->structureInput);
  IOSurfaceRoot               *root = FindIOSurfaceRoot ();
  if (root == nullptr) {
    return kIOReturnNotFound;
  }

  IOSurface *surface = root->lookupSurface (req->surfaceId, mOwningTask);
  root->release ();
  if (surface == nullptr) {
    return kIOReturnNotFound;
  }

  IOMemoryDescriptor *desc = surface->getMemoryDescriptor ();
  if (desc == nullptr) {
    surface->release ();
    return kIOReturnNoMemory;
  }
  desc->retain ();

  uint64_t descLen   = (uint64_t)desc->getLength ();
  uint64_t allocSize = (uint64_t)surface->getAllocSize ();
  if ((allocSize == 0ULL) || (allocSize > descLen)) {
    allocSize = descLen;
  }
  uint64_t alignedSize = (allocSize + 0xFFFULL) & ~0xFFFULL;
  if ((alignedSize == 0ULL) || (alignedSize > kMaxAllocBytes)) {
    desc->release ();
    surface->release ();
    return kIOReturnBadArgument;
  }

  if (desc->prepare (kIODirectionInOut) != kIOReturnSuccess) {
    desc->release ();
    surface->release ();
    return kIOReturnVMError;
  }

  // Flush any initial CPU zero-fill lines to DRAM before mapping for non-coherent GPU access.
  {
    uint8_t                  *va      = nullptr;
    IOBufferMemoryDescriptor *bufDesc = OSDynamicCast (IOBufferMemoryDescriptor, desc);
    if (bufDesc != nullptr) {
      va = reinterpret_cast<uint8_t *> (bufDesc->getBytesNoCopy ());
    }
    if (va != nullptr) {
      Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)va, alignedSize);
    } else {
      IOMemoryMap *kmap = desc->createMappingInTask (kernel_task, 0, kIOMapAnywhere);
      if (kmap != nullptr) {
        Adreno::CleanInvalidateVa ((uint64_t)kmap->getVirtualAddress (), alignedSize);
        kmap->release ();
      }
    }
  }

  uint64_t gpuIova = mProvider->smmu ()->allocGpuIova (alignedSize);
  if (gpuIova == 0ULL) {
    desc->complete (kIODirectionInOut);
    desc->release ();
    surface->release ();
    return kIOReturnNoSpace;
  }

  if (!mProvider->smmu ()->mapGpuBuffer (desc, gpuIova, alignedSize, false, false)) {
    mProvider->smmu ()->freeGpuIova (gpuIova, alignedSize);
    desc->complete (kIODirectionInOut);
    desc->release ();
    surface->release ();
    return kIOReturnError;
  }

  IOLockLock (mLock);
  int32_t slot = -1;
  for (uint32_t i = 0; i < kMaxClientBuffers; i++) {
    if (!mBuffers[i].inUse) {
      slot = (int32_t)i;
      break;
    }
  }
  if (slot < 0) {
    IOLockUnlock (mLock);
    mProvider->smmu ()->unmapGpuBuffer (gpuIova, alignedSize);
    mProvider->smmu ()->freeGpuIova (gpuIova, alignedSize);
    desc->complete (kIODirectionInOut);
    desc->release ();
    surface->release ();
    return kIOReturnNoResources;
  }

  uint32_t      handle = mNextHandle++;
  ClientBuffer &buf    = mBuffers[slot];
  buf.inUse            = true;
  buf.handle           = handle;
  buf.desc             = desc;
  buf.surfaceRef       = surface;
  buf.userMap          = nullptr;
  buf.gpuIova          = gpuIova;
  buf.size             = alignedSize;
  buf.cpuAddr          = 0ULL;
  buf.cached           = true;
  buf.ownsPrepare      = true;
  IOLockUnlock (mLock);

  AcAdrenoAllocResp resp = {};
  resp.handle            = handle;
  resp.width             = surface->getWidth ();
  resp.height            = surface->getHeight ();
  resp.bytesPerRow       = surface->getBytesPerRow ();
  resp.pixelFormat       = surface->getPixelFormat ();
  resp.gpuIova           = gpuIova;
  resp.cpuAddress        = 0ULL;
  resp.size              = alignedSize;
  memcpy (args->structureOutput, &resp, sizeof (resp));
  args->structureOutputSize = sizeof (resp);
  return kIOReturnSuccess;
}

IOReturn
IOAccelQcomAdrenoUserClient::methodSubmitIB (IOExternalMethodArguments *args)
{
  if ((args->structureInput == nullptr) || (args->structureInputSize < sizeof (AcAdrenoSubmitReq)) ||
      (args->structureOutput == nullptr) || (args->structureOutputSize < sizeof (AcAdrenoSubmitResp))) {
    return kIOReturnBadArgument;
  }

  const AcAdrenoSubmitReq *req     = reinterpret_cast<const AcAdrenoSubmitReq *> (args->structureInput);
  uint64_t                 ibBytes = (uint64_t)req->ibDwords * 4ULL;

  IOLockLock (mLock);
  bool valid = validateIovaRangeLocked (req->ibGpuIova, ibBytes);
  IOLockUnlock (mLock);
  if (!valid) {
    return kIOReturnBadArgument;
  }

  uint64_t fence = 0ULL;
  IOReturn kr =
    mProvider->submitIndirectBuffer (req->ibGpuIova, req->ibDwords, (req->flags & kAcAdrenoSubmitWait) != 0u, &fence);
  if (kr != kIOReturnSuccess) {
    return kr;
  }

  AcAdrenoSubmitResp resp = {fence};
  memcpy (args->structureOutput, &resp, sizeof (resp));
  args->structureOutputSize = sizeof (resp);
  return kIOReturnSuccess;
}

IOReturn
IOAccelQcomAdrenoUserClient::methodSubmitIBs (IOExternalMethodArguments *args)
{
  if ((args->structureInput == nullptr) || (args->structureInputSize < 8u) || (args->structureOutput == nullptr) ||
      (args->structureOutputSize < sizeof (AcAdrenoSubmitResp))) {
    return kIOReturnBadArgument;
  }

  const AcAdrenoSubmitBatchReq *req = reinterpret_cast<const AcAdrenoSubmitBatchReq *> (args->structureInput);
  if ((req->count == 0u) || (req->count > kAcAdrenoMaxBatchIBs)) {
    return kIOReturnBadArgument;
  }
  size_t needBytes = 8u + ((size_t)req->count * sizeof (AcAdrenoIbEntry));
  if (args->structureInputSize < needBytes) {
    return kIOReturnBadArgument;
  }

  IOLockLock (mLock);
  bool valid = true;
  for (uint32_t i = 0; i < req->count; i++) {
    uint64_t ibBytes = (uint64_t)req->entries[i].ibDwords * 4ULL;
    if (!validateIovaRangeLocked (req->entries[i].ibGpuIova, ibBytes)) {
      valid = false;
      break;
    }
  }
  IOLockUnlock (mLock);
  if (!valid) {
    return kIOReturnBadArgument;
  }

  uint64_t fence = 0ULL;
  IOReturn kr =
    mProvider->submitIndirectBuffers (req->entries, req->count, (req->flags & kAcAdrenoSubmitWait) != 0u, &fence);
  if (kr != kIOReturnSuccess) {
    return kr;
  }

  AcAdrenoSubmitResp resp = {fence};
  memcpy (args->structureOutput, &resp, sizeof (resp));
  args->structureOutputSize = sizeof (resp);
  return kIOReturnSuccess;
}

IOReturn
IOAccelQcomAdrenoUserClient::methodWaitFence (IOExternalMethodArguments *args)
{
  if (args->scalarInputCount < 1u) {
    return kIOReturnBadArgument;
  }
  uint64_t targetFence = args->scalarInput[0];
  uint32_t timeoutMs   = (args->scalarInputCount >= 2u) ? (uint32_t)args->scalarInput[1] : 1000u;
  uint64_t completed   = 0ULL;

  IOReturn kr = mProvider->waitFence (targetFence, timeoutMs, &completed);
  if ((kr == kIOReturnTimeout) || (kr == kIOReturnDeviceError)) {
    char pname[32] = {};
    proc_selfname (pname, sizeof (pname));
    IOLog ("IOAccelQcomAdrenoUserClient: waitFence FAIL pid=%d (%s) target=%llu comp=%llu timeout=%ums kr=0x%x\n",
           proc_selfpid (), pname, (unsigned long long)targetFence, (unsigned long long)completed, timeoutMs, kr);
    mProvider->recoverIfStuck (targetFence, pname);
  }
  if (args->scalarOutputCount >= 1u) {
    args->scalarOutput[0] = completed;
  }
  return kr;
}

IOReturn
IOAccelQcomAdrenoUserClient::methodBlit2D (IOExternalMethodArguments *args)
{
  if ((args->structureInput == nullptr) || (args->structureInputSize < sizeof (AcAdrenoBlit2DReq)) ||
      (args->structureOutput == nullptr) || (args->structureOutputSize < sizeof (AcAdrenoSubmitResp))) {
    return kIOReturnBadArgument;
  }

  const AcAdrenoBlit2DReq *req         = reinterpret_cast<const AcAdrenoBlit2DReq *> (args->structureInput);
  uint64_t                 dstEndBytes = (uint64_t)(req->dstY + req->height) * (uint64_t)req->dstPitch;

  IOLockLock (mLock);
  bool valid = validateIovaRangeLocked (req->dstIova, dstEndBytes);
  if (valid && (req->op == kAcAdrenoBlitOpCopy)) {
    uint64_t srcEndBytes = (uint64_t)req->srcHeight * (uint64_t)req->srcPitch;
    valid                = validateIovaRangeLocked (req->srcIova, srcEndBytes);
  }
  IOLockUnlock (mLock);
  if (!valid) {
    return kIOReturnBadArgument;
  }

  uint64_t fence = 0ULL;
  IOReturn kr    = mProvider->submitBlit2D (*req, &fence);
  if (kr != kIOReturnSuccess) {
    return kr;
  }

  AcAdrenoSubmitResp resp = {fence};
  memcpy (args->structureOutput, &resp, sizeof (resp));
  args->structureOutputSize = sizeof (resp);
  return kIOReturnSuccess;
}

IOReturn
IOAccelQcomAdrenoUserClient::methodFlushCache (IOExternalMethodArguments *args)
{
  if (args->scalarInputCount < 1u) {
    return kIOReturnBadArgument;
  }
  uint32_t handle = (uint32_t)args->scalarInput[0];
  uint64_t offset = (args->scalarInputCount >= 2u) ? args->scalarInput[1] : 0ULL;
  uint64_t length = (args->scalarInputCount >= 3u) ? args->scalarInput[2] : 0ULL;

  bool                found = false;
  IOMemoryDescriptor *desc  = nullptr;
  IOLockLock (mLock);
  for (uint32_t i = 0; i < kMaxClientBuffers; i++) {
    ClientBuffer &b = mBuffers[i];
    if (b.inUse && (b.handle == handle)) {
      if (offset >= b.size) {
        IOLockUnlock (mLock);
        return kIOReturnBadArgument;
      }
      if ((length == 0ULL) || ((offset + length) > b.size)) {
        length = b.size - offset;
      }
      desc = b.desc;
      if (desc != nullptr) {
        desc->retain ();
      }
      found = true;
      break;
    }
  }
  IOLockUnlock (mLock);
  if (!found) {
    return kIOReturnNotFound;
  }
  if (desc == nullptr) {
    return kIOReturnSuccess;
  }

  uint8_t                  *va      = nullptr;
  IOBufferMemoryDescriptor *bufDesc = OSDynamicCast (IOBufferMemoryDescriptor, desc);
  if (bufDesc != nullptr) {
    va = reinterpret_cast<uint8_t *> (bufDesc->getBytesNoCopy ());
  }
  if (va != nullptr) {
    Adreno::CleanInvalidateVa ((uint64_t)(uintptr_t)(va + offset), length);
  } else {
    IOMemoryMap *kmap = desc->createMappingInTask (kernel_task, 0, kIOMapAnywhere);
    if (kmap != nullptr) {
      Adreno::CleanInvalidateVa ((uint64_t)kmap->getVirtualAddress () + offset, length);
      kmap->release ();
    } else {
      IOLog ("IOAccelQcomAdrenoUserClient: flushCache kernel map failed handle=%u len=%llu\n", handle,
             (unsigned long long)length);
    }
  }
  desc->release ();
  return kIOReturnSuccess;
}

IOReturn
IOAccelQcomAdrenoUserClient::methodLog (IOExternalMethodArguments *args)
{
  if ((args->structureInput == nullptr) || (args->structureInputSize == 0u)) {
    return kIOReturnBadArgument;
  }
  char   msg[192];
  size_t len = (args->structureInputSize < (sizeof (msg) - 1u)) ? args->structureInputSize : (sizeof (msg) - 1u);
  memcpy (msg, args->structureInput, len);
  msg[len] = '\0';
  IOLog ("AcAdrenoMetal[%d]: %s\n", proc_selfpid (), msg);
  return kIOReturnSuccess;
}

IOReturn
IOAccelQcomAdrenoUserClient::externalMethod (uint32_t selector, IOExternalMethodArguments *args,
                                             IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
  (void)dispatch;
  (void)target;
  (void)reference;

  if (mProvider == nullptr) {
    return kIOReturnNotAttached;
  }

  switch (selector) {
    case kAcAdrenoMethodGetInfo:
      return methodGetInfo (args);
    case kAcAdrenoMethodAllocBuffer:
      return methodAllocBuffer (args);
    case kAcAdrenoMethodFreeBuffer:
      return methodFreeBuffer (args);
    case kAcAdrenoMethodMapIOSurface:
      return methodMapIOSurface (args);
    case kAcAdrenoMethodSubmitIB:
      return methodSubmitIB (args);
    case kAcAdrenoMethodSubmitIBs:
      return methodSubmitIBs (args);
    case kAcAdrenoMethodWaitFence:
      return methodWaitFence (args);
    case kAcAdrenoMethodBlit2D:
      return methodBlit2D (args);
    case kAcAdrenoMethodFlushCache:
      return methodFlushCache (args);
    case kAcAdrenoMethodLog:
      return methodLog (args);
    default:
      return kIOReturnUnsupported;
  }
}
