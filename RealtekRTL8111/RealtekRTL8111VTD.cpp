//
//  RealtekRTL8111VTD.cpp
//  RealtekRTL8111
//
//  Created by Laura Müller on 26.11.25.
//  Copyright © 2025 Laura Müller. All rights reserved.
//
//  Modified in December 2026 by EitaPreulaJhol, see changelog in README.md.
//

#include "RealtekRTL8111.hpp"

#ifndef MIN
#define MIN(a,b) (((a)<(b))?(a):(b))
#endif /* MIN */

#define next_page(x) trunc_page(x + PAGE_SIZE)

#pragma mark --- initialisation methods for AppleVTD support ---

bool RTL8111::setupRxMap()
{
    IOMemoryDescriptor *md;
    IOPhysicalAddress pa;
    IOByteCount offset;
    UInt64 word1;
    UInt32 end;
    UInt32 i, n, idx;
    bool result = false;

    /* Alloc ixgbeRxBufferInfo. */
    rxMapMem = IOMallocZero(kRxMapMemSize);
    
    if (!rxMapMem) {
        IOLog("Couldn't alloc rx map.\n");
        goto done;
    }
    rxMapInfo = (rtlRxMapInfo *)rxMapMem;
    
    /* Setup Ranges for IOMemoryDescriptors. */
    for (i = 0; i < kNumRxDesc; i++) {
        rxMapInfo->rxMemRange[i].address = (IOVirtualAddress)mbuf_datastart(rxBufArray[i].mbuf);
        rxMapInfo->rxMemRange[i].length = PAGE_SIZE;
    }

    /* Alloc IOMemoryDescriptors. */
    for (i = 0, idx = 0; i < kNumRxMemDesc; i++, idx += kRxMemBatchSize) {
        md = IOMemoryDescriptor::withOptions(&rxMapInfo->rxMemRange[idx], kRxMemBatchSize, 0, kernel_task, (kIOMemoryTypeVirtual | kIODirectionIn | kIOMemoryAsReference), mapper);
        
        if (!md) {
            IOLog("Couldn't alloc IOMemoryDescriptor.\n");
            goto error_rx_desc;
        }
        if (md->prepare() != kIOReturnSuccess) {
            IOLog("IOMemoryDescriptor::prepare() failed.\n");
            goto error_prep;
        }
        rxMapInfo->rxMemIO[i] = md;
        offset = 0;
        end = idx + kRxMemBatchSize;
        word1 = (kRxBufferSize | DescOwn);

        for (n = idx; n < end; n++) {
            if (n == kRxLastDesc)
                word1 |= RingEnd;
            
            pa = md->getPhysicalSegment(offset, NULL);
            rxBufArray[n].phyAddr = pa;
            
            rxDescArray[i].buf.blen = OSSwapHostToLittleInt64(word1);
            rxDescArray[i].buf.addr = OSSwapHostToLittleInt64(rxBufArray[i].phyAddr);

            offset += PAGE_SIZE;
        }
    }
    result = true;
    
done:
    return result;
            
error_prep:
    md->complete();
    RELEASE(md);

error_rx_desc:
    if (rxMapMem) {
        for (i = 0; i < kNumRxMemDesc; i++) {
            md = rxMapInfo->rxMemIO[i];
                            
            if (md) {
                md->complete();
                md->release();
            }
            rxMapInfo->rxMemIO[i] = NULL;
        }
        IOFree(rxMapMem, kRxMapMemSize);
        rxMapMem = NULL;
    }
    goto done;
}

void RTL8111::freeRxMap()
{
    IOMemoryDescriptor *md;
    UInt32 i;

    if (rxMapMem) {
        for (i = 0; i < kNumRxMemDesc; i++) {
            md = rxMapInfo->rxMemIO[i];
                            
            if (md) {
                md->complete();
                md->release();
            }
            rxMapInfo->rxMemIO[i] = NULL;
        }
        IOFree(rxMapMem, kRxMapMemSize);
        rxMapMem = NULL;
    }
}

bool RTL8111::setupTxMap()
{
    bool result = false;

    txMapMem = IOMallocZero(kTxMapMemSize);
    
    if (!txMapMem) {
        IOLog("Couldn't alloc memory for tx map.\n");
        goto done;
    }
    txMapInfo = (rtlTxMapInfo *)txMapMem;
    
    txMapInfo->txNextMem2Use = 0;
    txMapInfo->txNextMem2Free = 0;
    txMapInfo->txNumFreeMem = kNumTxMemDesc;

    result = true;
    
done:
    return result;
}

void RTL8111::freeTxMap()
{
    UInt32 i;

    if (txMapMem) {
        for (i = 0; i < kNumTxMemDesc; i++) {
            if (txMapInfo->txMemIO[i]) {
                txMapInfo->txMemIO[i]->complete();
                txMapInfo->txMemIO[i]->release();
                txMapInfo->txMemIO[i] = NULL;
            }
        }
        IOFree(txMapMem, kTxMapMemSize);
        txMapMem = NULL;
    }
}

#pragma mark --- interrupt methods for AppleVTD support ---

void RTL8111::interruptOccurredVTD(OSObject *client, IOInterruptEventSource *src, int count)
{
    UInt32 packets;
    UInt16 status;
    
    WriteReg16(IntrMask, 0x0000);
    status = ReadReg16(IntrStatus);
    
    /* hotplug/major error/no more work/shared irq */
    if ((status == 0xFFFF) || !status)
        goto done;
    
    if (status & SYSErr) {
        pciErrorInterrupt();
        goto done;
    }
    if (!polling) {
        /* Rx interrupt */
        if (status & (RxOK | RxDescUnavail | RxFIFOOver)) {
            packets = rxInterruptVTD(netif, kNumRxDesc, NULL, NULL);
            
            if (packets)
                netif->flushInputQueue();
        }
        /* Tx interrupt */
        if (status & (TxOK | TxErr | TxDescUnavail))
            txInterrupt();
    }
    if (status & LinkChg)
        checkLinkStatus();
    
done:
    WriteReg16(IntrStatus, status);
    WriteReg16(IntrMask, intrMask);
}


#pragma mark --- DMA diagnostics ---

/* Uptime in ms. */
static UInt32 diagUptime()
{
    UInt64 now, ns;

    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &ns);

    return (UInt32)(ns / 1000000);
}

/* Append to a buffer of kDiagBufSize. Text which doesn't fit is truncated. */
static void diagAppend(char *buf, UInt32 *pos, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (*pos >= kDiagBufSize - 1)
        return;

    va_start(ap, fmt);
    n = vsnprintf(buf + *pos, kDiagBufSize - *pos, fmt, ap);
    va_end(ap);

    if (n > 0)
        *pos = min(*pos + (UInt32)n, (UInt32)(kDiagBufSize - 1));
}

/*
 * AppleVTD returns the address unchanged when there is no mapping for it.
 */
bool RTL8111::diagIsMapped(UInt64 addr)
{
    if (!addr)
        return false;
    
    return mapper ? (mapper->mapToPhysicalAddress(addr) != addr) : true;
}

void RTL8111::diagPublish(const char *key, const char *suffix, const char *text)
{
    char name[64];

    snprintf(name, sizeof(name), "Diag%02u-%s-%s", (unsigned int)diag.events, key, suffix);
    setProperty(name, text);
}

/*
 * Save rings, NIC registers and recently unmapped addresses in the registry.
 * Called on the workloop before the NIC is reset. The first kDiagMaxEvents
 * events are kept.
 */
void RTL8111::diagRecordEvent(const char *key)
{
    char *buf;
    UInt64 addr;
    UInt32 pos, i, index, opts1, first;
    UInt32 pending = kNumTxDesc - txNumFreeDesc;
    UInt32 own = 0, noAddr = 0, unmapped = 0;
    UInt32 now = diagUptime();
    
    if (diag.events >= kDiagMaxEvents)
        return;
    
    buf = (char *)IOMallocZero(kDiagBufSize);
    
    if (!buf)
        return;

    diag.events++;

    /* General state and NIC registers. */
    pos = 0;
    diagAppend(buf, &pos, "uptimeMs=%u initialPciStatus=0x%x dmaFaults=%u polling=%d tso4=%d tso6=%d ", (unsigned int)now, diag.initialStatus, (unsigned int)diag.dmaFaults, polling, enableTSO4, enableTSO6);
    diagAppend(buf, &pos, "ChipCmd=0x%x TxPoll=0x%x TxConfig=0x%x RxConfig=0x%x IMR=0x%x ", ReadReg8(ChipCmd), ReadReg8(TxPoll), (unsigned int)ReadReg32(TxConfig), (unsigned int)ReadReg32(RxConfig), ReadReg16(IntrMask));
    diagAppend(buf, &pos, "txRingReg=0x%x%08x txRing=0x%llx/%d rxRingReg=0x%x%08x rxRing=0x%llx/%d ",
               (unsigned int)ReadReg32(TxDescStartAddrHigh), (unsigned int)ReadReg32(TxDescStartAddrLow), (unsigned long long)txPhyAddr, diagIsMapped(txPhyAddr),
               (unsigned int)ReadReg32(RxDescAddrHigh), (unsigned int)ReadReg32(RxDescAddrLow), (unsigned long long)rxPhyAddr, diagIsMapped(rxPhyAddr));
    diagAppend(buf, &pos, "afterTxRing=0x%llx/%d afterRxRing=0x%llx/%d ", (unsigned long long)(txPhyAddr + kTxDescSize), diagIsMapped(txPhyAddr + kTxDescSize), (unsigned long long)(rxPhyAddr + kRxDescSize), diagIsMapped(rxPhyAddr + kRxDescSize));
    diagAppend(buf, &pos, "stat=0x%llx/%d statBusy=%d", (unsigned long long)statPhyAddr, diagIsMapped(statPhyAddr), (ReadReg32(CounterAddrLow) & CounterDump) ? 1 : 0);
    diagPublish(key, "Regs", buf);

    /* Check all pending tx descriptors and dump those around the dirty index. */
    pos = 0;
    first = 0xffff;
    
    for (i = 0; i < pending; i++) {
        index = (txDirtyDescIndex + i) & kTxDescMask;
        addr = OSSwapLittleToHostInt64(txDescArray[index].cmd.addr);
        
        if (OSSwapLittleToHostInt32(txDescArray[index].cmd.opts1) & DescOwn)
            own++;
        
        if (!addr)
            noAddr++;
        
        if (!diagIsMapped(addr)) {
            if (!unmapped++)
                first = index;
        }
    }
    diagAppend(buf, &pos, "pending=%u own=%u noAddr=%u UNMAPPED=%u first=%u | idx:opts1/opts2/addr/mapped", (unsigned int)pending, (unsigned int)own, (unsigned int)noAddr, (unsigned int)unmapped, (unsigned int)first);
    
    for (i = 0; i < 24; i++) {
        index = (txDirtyDescIndex - 6 + i) & kTxDescMask;
        addr = OSSwapLittleToHostInt64(txDescArray[index].cmd.addr);
        opts1 = OSSwapLittleToHostInt32(txDescArray[index].cmd.opts1);
        diagAppend(buf, &pos, " %u:%x/%x/%llx/%d", (unsigned int)index, (unsigned int)opts1, (unsigned int)OSSwapLittleToHostInt32(txDescArray[index].cmd.opts2), (unsigned long long)addr, diagIsMapped(addr));
    }
    diagPublish(key, "TxRing", buf);

    /* Check all rx descriptors owned by the NIC. */
    pos = 0;
    own = noAddr = unmapped = 0;
    first = 0xffff;
    
    for (i = 0; i < kNumRxDesc; i++) {
        if (!(OSSwapLittleToHostInt32(rxDescArray[i].cmd.opts1) & DescOwn))
            continue;
        
        addr = OSSwapLittleToHostInt64(rxDescArray[i].cmd.addr);
        own++;
        
        if (!addr)
            noAddr++;
        
        if (!diagIsMapped(addr)) {
            if (!unmapped++)
                first = i;
        }
    }
    diagAppend(buf, &pos, "own=%u noAddr=%u UNMAPPED=%u first=%u next=%u mapNext=%u | idx:opts1/addr/mapped", (unsigned int)own, (unsigned int)noAddr, (unsigned int)unmapped, (unsigned int)first, rxNextDescIndex, rxMapNextIndex);
    
    for (i = 0; i < 12; i++) {
        index = (rxNextDescIndex - 4 + i) & kRxDescMask;
        addr = OSSwapLittleToHostInt64(rxDescArray[index].cmd.addr);
        diagAppend(buf, &pos, " %u:%x/%llx/%d", (unsigned int)index, (unsigned int)OSSwapLittleToHostInt32(rxDescArray[index].cmd.opts1), (unsigned long long)addr, diagIsMapped(addr));
    }
    diagPublish(key, "RxRing", buf);
    
    /* Tx addresses which have been unmapped recently, latest first. */
    pos = 0;
    diagAppend(buf, &pos, "addr+pages@msAgo");
    
    for (i = 1; (i <= kDiagNumUnmapped) && (i <= diag.unmapNext); i++) {
        rtlDiagUnmap *um = &diag.unmapped[(diag.unmapNext - i) & (kDiagNumUnmapped - 1)];
        
        diagAppend(buf, &pos, " %llx+%u@%u", (unsigned long long)um->addr, (unsigned int)um->pages, (unsigned int)(now - um->time));
    }
    diagPublish(key, "Unmapped", buf);

    /* The last TSO packets, latest first. */
    pos = 0;
    diagAppend(buf, &pos, "idx:segs/length/mss/version@msAgo");

    for (i = 1; (i <= kDiagNumTso) && (i <= diag.tsoNext); i++) {
        rtlDiagTso *rec = &diag.tso[(diag.tsoNext - i) & (kDiagNumTso - 1)];

        diagAppend(buf, &pos, " %u:%u/%u/%u/v%u@%u", rec->index, rec->segs, (unsigned int)rec->length, rec->mss, rec->version, (unsigned int)(now - rec->time));
    }
    diagPublish(key, "Tso", buf);
    
    IOFree(buf, kDiagBufSize);
    diagPublishCounters();
}

/*
 * Called by outputStart() for every TSO packet. The records are only read by the
 * workloop after the transmitter has stalled, so that no lock is needed.
 */
void RTL8111::diagRecordTso(mbuf_t m, UInt32 index, UInt32 numSegs, UInt32 mssValue, bool ipv6)
{
    rtlDiagTso *rec = &diag.tso[diag.tsoNext++ & (kDiagNumTso - 1)];
    UInt32 length = (UInt32)mbuf_pkthdr_len(m);

    rec->time = diagUptime();
    rec->length = length;
    rec->index = (UInt16)index;
    rec->segs = (UInt16)numSegs;
    rec->mss = (UInt16)mssValue;
    rec->version = ipv6 ? 6 : 4;

    diag.txTsoPackets++;

    if (length > diag.tsoMaxLen)
        diag.tsoMaxLen = length;

    if (length > LSO_64K)
        diag.tsoOver++;

    if (length <= mssValue + (ipv6 ? kMinL4HdrOffsetV6 : kMinL4HdrOffsetV4) + sizeof(struct tcphdr))
        diag.tsoSmall++;
}

void RTL8111::diagPublishCounters()
{
    char info[512];

    snprintf(info, sizeof(info), "txRing=0x%llx afterTxRing=0x%llx/%d rxRing=0x%llx afterRxRing=0x%llx/%d",
             (unsigned long long)txPhyAddr, (unsigned long long)(txPhyAddr + kTxDescSize), diagIsMapped(txPhyAddr + kTxDescSize),
             (unsigned long long)rxPhyAddr, (unsigned long long)(rxPhyAddr + kRxDescSize), diagIsMapped(rxPhyAddr + kRxDescSize));
    setProperty("RingGuard", info);
    
    snprintf(info, sizeof(info), "uptimeMs=%u initialPciStatus=0x%x dmaFaults=%u events=%u txPackets=%u txTso=%u txMaxSegs=%u txDropped=%u txMapFailed=%u txMapNoAddr=%u txMapFull=%u rxMapFailed=%u rxMapNoAddr=%u tsoMaxLen=%u tsoOver64000=%u tsoSmall=%u",
             (unsigned int)diagUptime(), diag.initialStatus, (unsigned int)diag.dmaFaults, (unsigned int)diag.events,
             (unsigned int)diag.txPackets, (unsigned int)diag.txTsoPackets, (unsigned int)diag.txMaxSegs, (unsigned int)diag.txDropped,
             (unsigned int)diag.txMapFailed, (unsigned int)diag.txMapNoAddr, useAppleVTD ? (unsigned int)txMapInfo->txNumMapFull : 0,
             (unsigned int)diag.rxMapFailed, (unsigned int)diag.rxMapNoAddr,
             (unsigned int)diag.tsoMaxLen, (unsigned int)diag.tsoOver, (unsigned int)diag.tsoSmall);
    setProperty("DmaCounters", info);
}

/*
 * Called once per second. The PCI status register tells us about an invalid DMA
 * access up to 3 seconds before the watchdog detects that tx has stalled.
 */
void RTL8111::diagCheckPciStatus()
{
    UInt16 status = pciDevice->configRead16(kIOPCIConfigStatus);
    
    if ((status != 0xffff) && (status & kDiagPciErrMask)) {
        diag.dmaFaults++;
        publishTxStallInfo("LastDmaFault");
    }
    if ((diag.ticks++ % kDiagPublishTicks) == 0)
        diagPublishCounters();
}

#pragma mark --- tx methods for AppleVTD support ---

/*
 * Check if there is an IOMemoryDescriptor left to map another tx packet.
 */
bool RTL8111::txMapAvailable()
{
    if (!useAppleVTD || (txMapInfo->txNumFreeMem > 1))
        return true;

    txMapInfo->txNumMapFull++;
    return false;
}

/*
 * Clear latched PCI error bits (they are all RW1C), so that the values published
 * by publishTxStallInfo() belong to the current problem.
 */
void RTL8111::clearPciErrors()
{
    IOByteCount aer = 0;
    UInt8 cap = 0;

    pciDevice->configWrite16(kIOPCIConfigStatus, 0xf900);

    if (pciDevice->findPCICapability(kIOPCIPCIExpressCapability, &cap) && cap)
        pciDevice->configWrite16(cap + 0x0a, 0x000f);

    if (pciDevice->extendedFindPCICapability(kIOPCIExpressErrorReportingCapability, &aer) && aer)
        pciDevice->configWrite32(aer + 0x04, 0xffffffff);
}

/*
 * Save the transmitter's state in the registry because kernel log messages
 * might get lost.
 */
void RTL8111::publishTxStallInfo(const char *key)
{
    char info[384];
    IOByteCount aer = 0;
    UInt32 dirty = txDirtyDescIndex;
    UInt32 aerStatus = 0;
    UInt16 devStatus = 0;
    UInt16 pciStatus = pciDevice->configRead16(kIOPCIConfigStatus);
    UInt8 cap = 0;

    if (pciDevice->findPCICapability(kIOPCIPCIExpressCapability, &cap) && cap)
        devStatus = pciDevice->configRead16(cap + 0x0a);

    if (pciDevice->extendedFindPCICapability(kIOPCIExpressErrorReportingCapability, &aer) && aer)
        aerStatus = pciDevice->configRead32(aer + 0x04);

    snprintf(info, sizeof(info), "pciStatus=0x%x devStatus=0x%x aer=0x%x ISR=0x%x free=%d dirty=%u next=%u opts1=0x%x addr=0x%llx freeMem=%d memUse=%u memFree=%u done=%u mapFull=%u",
             pciStatus, devStatus, (unsigned int)aerStatus,
             ReadReg16(IntrStatus), (int)txNumFreeDesc, (unsigned int)dirty, (unsigned int)txNextDescIndex,
             (unsigned int)OSSwapLittleToHostInt32(txDescArray[dirty].cmd.opts1),
             (unsigned long long)OSSwapLittleToHostInt64(txDescArray[dirty].cmd.addr),
             useAppleVTD ? txMapInfo->txNumFreeMem : 0, useAppleVTD ? txMapInfo->txNextMem2Use : 0,
             useAppleVTD ? txMapInfo->txNextMem2Free : 0, useAppleVTD ? txMapInfo->txNumDone : 0,
             useAppleVTD ? (unsigned int)txMapInfo->txNumMapFull : 0);
    setProperty(key, info);
    diagRecordEvent(key);
    clearPciErrors();
}

/*
 * Map a tx packet for read DMA access by the NIC.
 * The packet is split up into physical contiguous segments
 * and an IOMemoryDescriptor is used to map all segments for
 * DMA access.
 */
UInt32 RTL8111::txMapPacket(mbuf_t packet,
                            IOPhysicalSegment *vector,
                            UInt32 maxSegs)
{
    IOMemoryDescriptor *md = NULL;
    IOAddressRange *srcRange;
    IOAddressRange *dstRange;
    mbuf_t m;
    IOVirtualAddress d;
    IOByteCount offset;
    UInt64 len, l;
    UInt32 segIndex = 0;
    UInt32 i;
    UInt16 saveMem;
    bool result = false;

    if (packet && vector && maxSegs) {
        srcRange = txMapInfo->txSCRange;
        m = packet;
        
        /*
         * Split up the packet into virtual contiguos segments.
         */
        if (mbuf_next(m) == 0) {
            d = (IOVirtualAddress)mbuf_data(m);
            len = mbuf_len(m);
            
            if ( trunc_page(d) == trunc_page(d + len - 1) ) {
                srcRange[0].address = d;
                srcRange[0].length = len;
                segIndex = 1;
                goto map;
            }
        }
        do {
            d = (IOVirtualAddress)mbuf_data(m);
            
            for (len = mbuf_len(m); len; d += l, len -= l) {
                l = MIN(len, PAGE_SIZE);
                l = MIN(next_page(d), d + l) - d;
                
                if (segIndex < maxSegs) {
                    srcRange[segIndex].address = d;
                    srcRange[segIndex].length = l;
                } else {
                    segIndex = 0;
                    goto done;
                }
                segIndex++;
            }
            m = mbuf_next(m);
        } while (m);
map:
        /*
         * Get IORanges, fill in the virtual segments and grab
         * an IOMemoryDescriptor to map the packet.
         */
        if (txMapInfo->txNumFreeMem > 1) {
            dstRange = &txMapInfo->txMemRange[txNextDescIndex];
            
            for (i = 0; i < segIndex; i++) {
                dstRange[i].address = (srcRange[i].address & ~PAGE_MASK);
                dstRange[i].length = PAGE_SIZE;
                srcRange[i].address &= PAGE_MASK;
            }
            OSAddAtomic16(-1, &txMapInfo->txNumFreeMem);
            saveMem = txMapInfo->txNextMem2Use++;
            txMapInfo->txNextMem2Use &= kTxMemDescMask;
            md = txMapInfo->txMemIO[saveMem];
            
            if (md) {
                result = md->initWithOptions(dstRange, segIndex, 0, kernel_task, (kIOMemoryTypeVirtual | kIODirectionOut | kIOMemoryAsReference), mapper);
            } else {
                md = IOMemoryDescriptor::withOptions(dstRange, segIndex, 0, kernel_task, (kIOMemoryTypeVirtual | kIODirectionOut | kIOMemoryAsReference), mapper);
                
                if (!md) {
                    DebugLog("Couldn't alloc IOMemoryDescriptor for tx packet.");
                    goto error_map;
                }
                txMapInfo->txMemIO[saveMem] = md;
                result = true;
            }
            if (!result) {
                DebugLog("Failed to init IOMemoryDescriptor for tx packet.");
                goto error_map;
            }
            if (md->prepare() != kIOReturnSuccess) {
                DebugLog("Failed to prepare() tx packet.");
                goto error_map;
            }
            md->setTag(kIOMemoryActive);
            offset = 0;

            /*
             * Get the physical segments and fill in the vector.
             */
            for (i = 0; i < segIndex; i++) {
                vector[i].location = md->getPhysicalSegment(offset, NULL);
                
                if (!vector[i].location) {
                    /* Never let the NIC access address 0. */
                    diag.txMapNoAddr++;
                    md->complete();
                    md->setTag(kIOMemoryInactive);
                    goto error_map;
                }
                vector[i].location += srcRange[i].address;
                vector[i].length = srcRange[i].length;

                //DebugLog("Phy. Segment %u addr: %llx, len: %llu\n", i, vector[i].location, vector[i].length);
                offset += PAGE_SIZE;
            }
        } else {
            /* Never return segments without valid addresses. */
            segIndex = 0;
        }
    }
    
done:
    return segIndex;

error_map:
    diag.txMapFailed++;
    txMapInfo->txNextMem2Use = saveMem;
    OSAddAtomic16(1, &txMapInfo->txNumFreeMem);

    segIndex = 0;
    goto done;
}

/*
 * Unmap the oldest completed tx packet and free it. Complete the
 * IOMemoryDecriptor and release it for reuse.
 */
void RTL8111::txUnmapPacket()
{
    UInt16 index = txMapInfo->txNextMem2Free;
    IOMemoryDescriptor *md = txMapInfo->txMemIO[index];
    mbuf_t m = txMapInfo->txMemMbuf[index];
    rtlDiagUnmap *um = &diag.unmapped[diag.unmapNext++ & (kDiagNumUnmapped - 1)];
    
    um->addr = md->getPhysicalSegment(0, NULL);
    um->pages = (UInt32)(md->getLength() >> PAGE_SHIFT);
    um->time = diagUptime();
    
    md->complete();
    md->setTag(kIOMemoryInactive);
    
    txMapInfo->txMemMbuf[index] = NULL;
    txMapInfo->txNumDone--;
    freePacket(m, kDelayFree);

    ++(txMapInfo->txNextMem2Free) &= kTxMemDescMask;
    OSAddAtomic16(1, &txMapInfo->txNumFreeMem);
}

/*
 * Add a completed packet to the list of packets to unmap and unmap
 * the oldest one when there are more than kTxUnmapDelay of them.
 * Packets complete in the same order as they have been mapped.
 */
void RTL8111::txDeferUnmap(mbuf_t m)
{
    UInt16 index = (txMapInfo->txNextMem2Free + txMapInfo->txNumDone) & kTxMemDescMask;

    txMapInfo->txMemMbuf[index] = m;
    txMapInfo->txNumDone++;

    if (txMapInfo->txNumDone > kTxUnmapDelay)
        txUnmapPacket();
}

/*
 * Unmap all completed packets.
 */
void RTL8111::txFlushUnmap()
{
    if (!txMapInfo->txNumDone)
        return;

    while (txMapInfo->txNumDone)
        txUnmapPacket();

    releaseFreePackets();
}

/*
 * Unmap everything and free completed packets. The NIC must have been stopped.
 */
void RTL8111::txResetMap()
{
    IOMemoryDescriptor *md;
    UInt32 i;

    for (i = 0; i < kNumTxMemDesc; i++) {
        md = txMapInfo->txMemIO[i];

        if (md && (md->getTag() == kIOMemoryActive)) {
            md->complete();
            md->setTag(kIOMemoryInactive);
        }
        if (txMapInfo->txMemMbuf[i]) {
            mbuf_freem_list(txMapInfo->txMemMbuf[i]);
            txMapInfo->txMemMbuf[i] = NULL;
        }
    }
    txMapInfo->txNextMem2Use = txMapInfo->txNextMem2Free = 0;
    txMapInfo->txNumDone = 0;
    txMapInfo->txNumFreeMem = kNumTxMemDesc;
}

#pragma mark --- rx methods for AppleVTD support ---

/*
 * Unmap a batch of rx buffers, replace them with new ones and map them.
 * @ring        The ring to map for
 * @index       The index of the first buffer in a batch to map.
 * @count       Number of batches to map.
 * @result      The index of the next batch to map.
 */
UInt16 RTL8111::rxMapBuffers(UInt16 index, UInt16 count)
{
    IOPhysicalAddress pa;
    IOMemoryDescriptor *md;
    UInt64 length;
    IOByteCount offset;
    UInt32 batch = count;
    UInt16 end, i;
    bool result;
    
    while (batch--) {
        /*
         * Get the coresponding IOMemoryDescriptor and complete
         * the mapping;
         */
        md = rxMapInfo->rxMemIO[index >> kRxMemBaseShift];
        md->complete();
        
        /*
         * Update IORanges with the addresses of the replaced buffers.
         */
        for (i = index, end = index + kRxMemBatchSize; i < end; i++) {
            if (rxBufArray[i].phyAddr == 0) {
                rxMapInfo->rxMemRange[i].address = (IOVirtualAddress)mbuf_datastart(rxBufArray[i].mbuf);
            }
        }
        /*
         * Prepare IOMemoryDescriptor with updated buffer addresses.
         */
        result = md->initWithOptions(&rxMapInfo->rxMemRange[index], kRxMemBatchSize, 0, kernel_task, kIOMemoryTypeVirtual | kIODirectionIn | kIOMemoryAsReference, mapper);

        if (!result) {
            IOLog("Failed to reinit rx IOMemoryDescriptor.\n");
            diag.rxMapFailed++;
            goto done;
        }
        if (md->prepare() != kIOReturnSuccess) {
            IOLog("Failed to prepare rx IOMemoryDescriptor.\n");
            diag.rxMapFailed++;
            goto done;
        }
        /*
         * Get physical addresses of the buffers and update buffer info,
         * as well as the descriptor ring with new addresses.
         */
        length = (kRxBufferSize | DescOwn);
        offset = 0;

        for (i = index, end = index + kRxMemBatchSize; i < end; i++) {
            if (i == kRxLastDesc)
                length |= RingEnd;
            
            pa = md->getPhysicalSegment(offset, NULL);
            rxBufArray[i].phyAddr = pa;
            
            if (!pa)
                diag.rxMapNoAddr++;
            
            rxDescArray[i].buf.addr = OSSwapHostToLittleInt64(pa);
            rxDescArray[i].buf.blen = OSSwapHostToLittleInt64(length);

            //DebugLog("rxDescArray[%u]: 0x%x %llu\n", i, (unsigned int)length, pa);
            offset += PAGE_SIZE;
        }
        wmb();
        
next_batch:
        /*
         * Update indices after every batch.
         */
        index = (index + kRxMemBatchSize) & kRxDescMask;
        rxMapNextIndex = index;
    }
    
done:
    return index;
}

UInt32 RTL8111::rxInterruptVTD(IONetworkInterface *interface, uint32_t maxCount, IOMbufQueue *pollQueue, void *context)
{
    RtlDmaDesc *desc = &rxDescArray[rxNextDescIndex];
    mbuf_t bufPkt, newPkt;
    UInt32 goodPkts = 0;
    UInt32 numMap = 0;
    UInt32 descStatus1, descStatus2;
    UInt32 pktSize;
    bool replaced;
    
    while (!((descStatus1 = OSSwapLittleToHostInt32(desc->cmd.opts1)) & DescOwn) && (goodPkts < maxCount)) {
        descStatus2 = OSSwapLittleToHostInt32(desc->cmd.opts2);
        pktSize = (descStatus1 & 0x1fff) - kIOEthernetCRCSize;
        bufPkt = rxBufArray[rxNextDescIndex].mbuf;
        //DebugLog("rxInterrupt(): descStatus1=0x%x, descStatus2=0x%x, pktSize=%u\n", descStatus1, descStatus2, pktSize);
        
        newPkt = rxPool->replaceOrCopyPacket(&bufPkt, pktSize, &replaced);
        
        if (!newPkt) {
            /* Allocation of a new packet failed so that we must leave the original packet in place. */
            DebugLog("replaceOrCopyPacket() failed.\n");
            etherStats->dot3RxExtraEntry.resourceErrors++;
            goto nextDesc;
        }
        
        /* If the packet was replaced we have to update the descriptor's buffer address. */
        if (replaced) {
            if (mbuf_next(bufPkt) != NULL) {
                DebugLog("Failed to get physical address.\n");
                etherStats->dot3RxExtraEntry.resourceErrors++;
                mbuf_freem_list(bufPkt);
                goto nextDesc;
            }
            rxBufArray[rxNextDescIndex].mbuf = bufPkt;
            rxBufArray[rxNextDescIndex].phyAddr = 0;
        }
        /* Set the length of the buffer. */
        mbuf_setlen(newPkt, pktSize);

        if (descStatus1 & LastFrag) {
            if (rxPacketHead) {
                /* This is the last buffer of a jumbo frame. */
                mbuf_setflags_mask(newPkt, 0, MBUF_PKTHDR);
                mbuf_setnext(rxPacketTail, newPkt);
                
                rxPacketSize += pktSize;
                rxPacketTail = newPkt;
            } else {
                /*
                 * We've got a complete packet in one buffer.
                 * It can be enqueued directly.
                 */
                rxPacketHead = newPkt;
                rxPacketSize = pktSize;
            }
            getChecksumResult(newPkt, descStatus1, descStatus2);
            
            /* Also get the VLAN tag if there is any. */
            if (descStatus2 & RxVlanTag)
                setVlanTag(rxPacketHead, OSSwapInt16(descStatus2 & 0xffff));
            
            mbuf_pkthdr_setlen(rxPacketHead, rxPacketSize);
            interface->enqueueInputPacket(rxPacketHead, pollQueue);
            
            rxPacketHead = rxPacketTail = NULL;
            rxPacketSize = 0;
            
            goodPkts++;
        } else {
            if (rxPacketHead) {
                /* We are in the middle of a jumbo frame. */
                mbuf_setflags_mask(newPkt, 0, MBUF_PKTHDR);
                mbuf_setnext(rxPacketTail, newPkt);
                
                rxPacketTail = newPkt;
                rxPacketSize += pktSize;
            } else {
                /* This is the first buffer of a jumbo frame. */
                rxPacketHead = rxPacketTail = newPkt;
                rxPacketSize = pktSize;
            }
        }

    nextDesc:
        /*
         * If a batch has been completed, increment the number of
         * batches, which need to be mapped.
         */
        if ((rxNextDescIndex & kRxMemDescMask) == kRxMemDescMask)
            numMap++;

        /* Get the next descriptor to process. */
        ++rxNextDescIndex &= kRxDescMask;
        desc = &rxDescArray[rxNextDescIndex];
    }
    if (numMap) {
        //DebugLog("rxMapNextIndex: %u, numMap: %u\n", rxMapNextIndex, numMap);
        rxMapBuffers(rxMapNextIndex, numMap);
    }
    return goodPkts;
}
