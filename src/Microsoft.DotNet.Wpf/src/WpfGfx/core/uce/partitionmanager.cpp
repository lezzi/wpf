// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.
// See the LICENSE file in the project root for more information.


//+-----------------------------------------------------------------------------
//

//
//  Abstract:
//      Definitions for the partition manager.
//
//------------------------------------------------------------------------------

#include "precomp.hpp"

#define TIMER_INTERVAL 10


MtDefine(CMediaControl, MILRender, "CMediaControl");

//
// This is the global partition manager.
//

CPartitionManager *g_pPartitionManager = NULL;

MtDefine(CPartitionManager, MILRender, "CPartitionManager");


#if ENABLE_PARTITION_MANAGER_LOG

//
// The partition manager log.
// 

DWORD g_PartitionManagerLog[1024] = { 0 };

volatile LONG g_PartitionManagerLogIndex = -1;


//+-----------------------------------------------------------------------------
//
//    Member:
//        CPartitionManager::LogEvent
// 
//    Synopsis:
//        Adds an entry to the partition manager's log
// 
//------------------------------------------------------------------------------

/* static */ 
void CPartitionManager::LogEvent(
    PartitionManagerEvent::FlagsEnum event,
    DWORD value // Masked with PartitionManagerEvent::Mask
    )
{
    LONG nCurrentIndex, nNextIndex;

    // Increment the current index in a thread-safe manner
    do
    {
        // Obtain the current index
        nCurrentIndex = g_PartitionManagerLogIndex;

        // Calculate the next index
        nNextIndex = (nCurrentIndex + 1) % ARRAY_SIZE(g_PartitionManagerLog);

        // Don't exchange unless g_PartitionManagerLogIndex is still nCurrentIndex
        //
        // Attempt an atomic assignment of the next index, until the current index 
        // hasn't changed since it was read
    } while (nCurrentIndex != InterlockedCompareExchange(
                                  &g_PartitionManagerLogIndex, 
                                  nNextIndex, 
                                  nCurrentIndex   
                                  ));

    g_PartitionManagerLog[nNextIndex] = 
        static_cast<DWORD>(event) | (value & PartitionManagerEvent::Mask);
}

#endif /* ENABLE_PARTITION_MANAGER_LOG */


//+-----------------------------------------------------------------------------
//
//    Member:
//        CPartitionManager constructor
// 
//------------------------------------------------------------------------------

CPartitionManager::CPartitionManager()
{
#if ENABLE_PARTITION_MANAGER_LOG
    LogEvent(PartitionManagerEvent::PartitionManagerCtor, static_cast<DWORD>(reinterpret_cast<UINT_PTR>(this)));
#endif /* ENABLE_PARTITION_MANAGER_LOG */

    InitializeListHead(&m_PartitionList);
    m_fShutdown = false;
    m_hevWork = NULL;
    m_hevBeat = NULL;
    m_cEvents = 0;
    m_nWorkerThreadPriority = THREAD_PRIORITY_ERROR_RETURN;
}


//+-----------------------------------------------------------------------
//
//  Member: CParititonMangager::~CPartitionManager 
//
//  Synopsis: Destructor
//
//------------------------------------------------------------------------

CPartitionManager::~CPartitionManager()
{
#if ENABLE_PARTITION_MANAGER_LOG
    LogEvent(PartitionManagerEvent::PartitionManagerDtor, static_cast<DWORD>(reinterpret_cast<UINT_PTR>(this)));
#endif /* ENABLE_PARTITION_MANAGER_LOG */

    ReleaseSchedulerResources();
}


//+-----------------------------------------------------------------------
//
//  Member: CPartitionManager::Create 
//
//  Synopsis:  Creates the global partition manager.  The supplied
//             handle is used to trigger the worker threads to wakeup
//             If no handle is supplied a waitable timer with a 
//             period of 10ms is used.
//
//  Returns: S_OK if succeeds
//
//------------------------------------------------------------------------
HRESULT CPartitionManager::Create(
    int nPriority,
    __deref_out_ecount(1) CPartitionManager **ppm
    )
{
    HRESULT hr = S_OK;
    CPartitionManager *pm = new CPartitionManager;
    IFCOOM(pm);
    
    IFC(pm->Initialize(nPriority));

    *ppm = pm;
    pm = NULL;
    
  Cleanup:
    delete pm;
    RRETURN(hr);
}

//+-----------------------------------------------------------------------
//
//  Member: CPartitionManager::GetComposedEventId 
//
//  Synopsis:  Gets the id used to create the named event singled
//             after each compose pass
//
//------------------------------------------------------------------------
HRESULT CPartitionManager::GetComposedEventId(
    __out_ecount(1) UINT *pcEventId
    )
{
    HRESULT hr = S_OK;
    Lock();
    if (m_rgpThread.GetCount())
    {
        IFC(m_rgpThread[0]->GetComposedEventId(pcEventId));
    }
    else
    {
        IFC(WGXERR_NOTINITIALIZED);
    }
Cleanup:
    Unlock();
    RRETURN(hr);
}

//+-----------------------------------------------------------------------------
//
//    Member:
//        CPartitionManager::Initialize
//
//    Synopsis:
//        Prepares the partition manager for first use.
//
//------------------------------------------------------------------------------

HRESULT 
CPartitionManager::Initialize(
    int nPriority
    )
{
    Assert(m_hevWork == NULL);
    HRESULT hr = S_OK;
    DWORD fEnableDebugControl = 0;
    HKEY hRegAvalonGraphics = NULL;

    g_pMediaControl = NULL;

    //
    // Check the registry key for enabling the control center.
    //

    if (SUCCEEDED(GetAvalonRegistrySettingsKey(
            &hRegAvalonGraphics, 
            FALSE /* HKEY LOCAL MACHINE */)))
    {
        RegReadDWORD(hRegAvalonGraphics,
            _T("EnableDebugControl"),
            &fEnableDebugControl);
    }

    if (fEnableDebugControl)
    {
#if DBG==1
        CSetDefaultMeter mtDefault(Mt(CMediaControl));
#endif
        WCHAR wszBuffer [64];
        DWORD pid = GetCurrentProcessId();

        //
        // *** ATTENTION    ATTENTION    ATTENTION    ATTENTION    ATTENTION ***
        //
        //  The next side-by-side release of this product needs to rename this
        //  again to prevent two different versions of this DLL from conflicting
        //  when creating the mapping!
        //
        //  This also needs updating in core\control\dll\exports.cs
        //
        // *** ATTENTION    ATTENTION    ATTENTION    ATTENTION    ATTENTION ***
        //
        
        IFC(StringCchPrintfW(wszBuffer, ARRAYSIZE(wszBuffer), L"wpfgfx_v0400-%d", pid));

        CPerformanceCounter::Initialize();

        IFC(CMediaControl::Create(
            wszBuffer,
            /*out*/ &g_pMediaControl
            ));
    }

    IFC(m_cs.Init());


    IFC(UpdateSchedulerSettings(nPriority));


Cleanup:
    if (hRegAvalonGraphics != NULL)
    {
        RegCloseKey(hRegAvalonGraphics);
    }

    RRETURN(hr);
}

//+-----------------------------------------------------------------------------
//
//    Member:
//        CPartitionManager::ReleaseSchedulerResources
//
//    Synopsis:
//        Cleans up scheduler related resources (wait handles, etc.).
//
//------------------------------------------------------------------------------

void
CPartitionManager::ReleaseSchedulerResources()
{
    if (m_hevBeat)
    {
        CloseHandle(m_hevBeat);
        m_hevBeat = NULL;
    }
    
    if (m_hevWork)
    {   
        CloseHandle(m_hevWork);
        m_hevWork = NULL;
    }

    m_cEvents = 0;
}


//+-----------------------------------------------------------------------
//
//  Member:CPartitionManager::CreateWorkerThread 
//
//  Synopsis:  Creates a worker thread object and associated thread
//
//  Returns: S_OK if succeeds
//
//------------------------------------------------------------------------
HRESULT CPartitionManager::CreateWorkerThread(int nPriority)
{
    HRESULT hr = S_OK;
    CPartitionThread *pThread = NULL;
    Lock();

    if (!m_fShutdown)
    {
        pThread = new CPartitionThread(this, nPriority);
        IFCOOM(pThread);
            
        IFC(pThread->Initialize());

        IFC(pThread->StartThread());

        m_rgpThread.Add(pThread);
    }
  Cleanup:
    if (FAILED(hr))
    {
        delete pThread;
    }
    Unlock();
    RRETURN(hr);
}

//+-----------------------------------------------------------------------
//
//  Member:
//      CPartitionManager::ScheduleBatchProcessing
//
//  Synopsis:
//      Requires worker thread to execute composition pass
//      in order to accept command batch[es].
//      Executing of this request can follow ASAP or can be
//      deferred till next frame, depending on worker thread
//      implementation.
//
//      The scheduling operation is atomically accompanied with
//      call to pPartition->EnqueueBatch() that hooks up the batch
//      to partition batch queue.
//
//      Also atomically, partition state is first of all checked
//      against zombie state. If the partitions is zombified,
//      the work is not scheduled, EnqueueBatch() is not being called,
//      and "false" value is returned. Caller is responsible for
//      detecting this and freeing the batch if necessary.
//
//  Returns:
//      "true": all done;
//      "false": partition is in zombie state, nothing done.
//
//------------------------------------------------------------------------
bool
CPartitionManager::ScheduleBatchProcessing(
    __inout_ecount(1) Partition * pPartition,
    __inout_ecount(1) CMilCommandBatch *pBatch
    )
{
    bool fResult = true;

    Lock();

    //
    // In the zombie state we ignore the PartitionCommandBatch types.
    // We schedule all other command batches so we can properly manipulate the channel tables in the partitions.
    //

    if ((pPartition->IsZombie()) && (pBatch->m_commandType == PartitionCommandBatch))
    {
        fResult = false;
    }
    else
    {
        pPartition->EnqueueBatch(pBatch);

        SetPartitionState(pPartition, PartitionStateNull, PartitionNeedsBatchProcessing);

        //
        // Set the event to signalled state to awake worker thread.
        //
        SetEvent(m_hevWork);
    }

    Unlock();

    return fResult;
}


//+-----------------------------------------------------------------------
//
//  Member:
//      CPartitionManager::ScheduleCompositionPass
//
//  Synopsis:
//      Requires worker thread to execute throttled composition pass.
//
//     This method can be called during composition pass
//     thus requesting next one. Worker thread implementation
//     should guarantee not falling into forever loop
//     either by waiting for next VBlank or sleeping.
//     
//     The delay is not guaranteed however: ScheduleBatchProcessing()
//     might cause immediate composition pass; when it happens
//     this request is considered executed. Callers should be
//     prepared for it and supply more ScheduleCompositionPass calls
//     if necessary.
//------------------------------------------------------------------------
void
CPartitionManager::ScheduleCompositionPass(
    __inout_ecount(1) Partition * pPartition
    )
{
    SetPartitionState(pPartition, PartitionStateNull, PartitionNeedsCompositionPass);

    //
    // Set the event to signalled state to awake worker thread.
    //

    SetEvent(m_hevWork);
}


//+-----------------------------------------------------------------------
//
//  Member:
//      CPartitionManager::ScheduleRenderingPass
//
//  Synopsis:
//      Requires worker thread to execute composition pass.
//      This requiest does not assume any delay on worker thread.
//
//------------------------------------------------------------------------
void
CPartitionManager::ScheduleRenderingPass(
    __inout_ecount(1) Partition * pPartition
    )
{
    SetPartitionState(pPartition, PartitionStateNull, PartitionNeedsRender);

    //
    // Set the event to signalled state to awake worker thread.
    //
    SetEvent(m_hevWork);
}


//+-----------------------------------------------------------------------
//
//  Member:
//      CPartitionManager::SchedulePresentAndCompleteProcessing
//
//  Synopsis:
//      By this call the caller declares that the partition has been
//      rendered and needs presenting.
//      Ensure that the partition is included in managers attention list,
//      mark the state flags correspondingly.
//
//------------------------------------------------------------------------
void
CPartitionManager::SchedulePresentAndCompleteProcessing(
    __inout_ecount(1) Partition * pPartition
    )
{
    // This routine should be called from worker thread.
    Assert(CurrentThreadIsWorkerThread());

    Assert(!pPartition->IsZombie());

    SetPartitionState(pPartition, PartitionIsBeingProcessed, PartitionNeedsPresent);
}

//+-----------------------------------------------------------------------
//
//  Member:
//      CPartitionManager::CompleteProcessing 
//
//  Synopsis:
//      Completes processing of a partition and updates its state.
//      If there is no more work for this partition, it will be removed
//      from the list.
//
//------------------------------------------------------------------------
void
CPartitionManager::CompleteProcessing(
    __inout_ecount(1) Partition * pPartition
    )
{
    // This routine should be called from worker thread.
    Assert(CurrentThreadIsWorkerThread());

    SetPartitionState(pPartition, PartitionIsBeingProcessed, PartitionStateNull);
}


//+-----------------------------------------------------------------------------
//
//  Zombie Beacon  (diagnostic side-channel -- SPIKE)
//
//  Best-effort, crash-proof, out-of-band notification emitted at the instant a
//  partition is zombified. It publishes a tiny fixed-layout record into a named
//  shared-memory block and signals a named manual-reset event. Any observer --
//  an in-process watchdog thread or a separate process -- can wait on the event
//  and learn about the zombie state *immediately*, with no dependency on the UI
//  thread, the managed back-channel, or a later SyncFlush. It also exposes the
//  real (pre-laundering) failure HRESULT that the back-channel throws away.
//
//  HARD REQUIREMENT: this must NEVER crash or throw into the render thread.
//   - The public entry point is wrapped in SEH; any fault (AV, etc.) is
//     swallowed and the beacon permanently disables itself.
//   - Every Win32 failure is ignored (best effort); WPF proceeds unchanged.
//   - It is purely observational: it mutates no WPF state and takes no WPF lock.
//   - Only ever called from the single render worker thread.
//
//------------------------------------------------------------------------------

namespace {

// Max render-thread stack frames captured at the zombify point. Raw return
// addresses; symbolized back-end with the wpfgfx_cor3.dll PDB.
const DWORD kMaxBeaconFrames = 32;

// Fixed on-the-wire layout shared verbatim with the managed consumer.
// pack(8), all fields naturally aligned => no padding. total size = 552 bytes.
// Keep in sync with the C# reader (ZombieBeaconRecord).
#pragma pack(push, 8)
struct ZombieBeaconRecord
{
    volatile LONG   Sequence;                       // @0   bumped LAST; 0 == never fired
    DWORD           ProcessId;                      // @4   GetCurrentProcessId()
    DWORD           ThreadId;                        // @8   render thread that observed the failure
    DWORD           FrameCount;                      // @12  valid entries in Frames (zombify-point stack)
    ULONGLONG       TickCount;                       // @16  GetTickCount64() at publish
    LONG            OuterHr;                         // @24  laundered code (0x88980406 / OOM / OOVM)
    LONG            InnerHr;                         // @28  REAL root-cause HRESULT, pre-laundering
    ULONGLONG       Frames[kMaxBeaconFrames];        // @32  zombify-point return addresses (shallow)
    LONG            OriginHr;                        // @288 hr at the origin capture (should match InnerHr)
    DWORD           OriginFrameCount;                // @292 valid entries in OriginFrames
    ULONGLONG       OriginFrames[kMaxBeaconFrames];  // @296 ORIGIN (root-cause) return addresses (deep)
};
#pragma pack(pop)

// Beacon lifecycle state. Only ZB_Untried -> ZB_Initializing is contended; the
// winner of that CAS owns creation and drives the state to ZB_Ready/ZB_Failed.
enum ZombieBeaconState : LONG
{
    ZB_Failed       = -1,   // tried and failed (permanently disabled)
    ZB_Untried      =  0,   // not yet attempted
    ZB_Initializing =  1,   // a thread is creating the kernel objects
    ZB_Ready        =  2,   // objects published, beacon usable
};

volatile LONG       g_zombieBeaconState = ZB_Untried;
HANDLE              g_hZombieEvent      = NULL;
HANDLE              g_hZombieMap        = NULL;
ZombieBeaconRecord *g_pZombieRec        = NULL;

// Lazily create-or-open the named kernel objects. Whichever side (this DLL or
// the consumer) runs first creates them; the other opens the same objects by
// name. Manual-reset so a consumer that attaches *after* a zombie still sees it.
// Thread-safe: any of the (possibly several) render worker threads may call this
// concurrently. A single thread wins the CAS and initializes; the rest spin
// until it publishes a terminal state.
bool EnsureZombieBeacon()
{
    for (;;)
    {
        // Acquire load: pairs with the InterlockedExchange(ZB_Ready) release in
        // the init winner, so observing ZB_Ready guarantees the handles/record
        // it stored are visible. Matters on ARM64 (weak memory model); a plain
        // volatile read would not be an acquire there.
        LONG state = ReadAcquire(&g_zombieBeaconState);

        if (state == ZB_Ready)        return true;
        if (state == ZB_Failed)       return false;
        if (state == ZB_Initializing) { YieldProcessor(); continue; }

        // state == ZB_Untried: try to claim initialization. Loser re-evaluates.
        if (InterlockedCompareExchange(&g_zombieBeaconState, ZB_Initializing, ZB_Untried) == ZB_Untried)
        {
            break;  // we own initialization
        }
    }

    DWORD pid = GetCurrentProcessId();
    WCHAR evtName[64];
    WCHAR mapName[64];

    if (FAILED(StringCchPrintfW(evtName, ARRAYSIZE(evtName), L"Local\\WpfRenderZombie_Evt_%u", pid)) ||
        FAILED(StringCchPrintfW(mapName, ARRAYSIZE(mapName), L"Local\\WpfRenderZombie_Map_%u", pid)))
    {
        InterlockedExchange(&g_zombieBeaconState, ZB_Failed);
        return false;
    }

    HANDLE hMap = CreateFileMappingW(
        INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
        0, sizeof(ZombieBeaconRecord), mapName);

    ZombieBeaconRecord *pRec = NULL;
    if (hMap != NULL)
    {
        pRec = static_cast<ZombieBeaconRecord*>(
            MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(ZombieBeaconRecord)));
    }

    HANDLE hEvent = CreateEventW(NULL, TRUE /*manual reset*/, FALSE /*nonsignaled*/, evtName);

    if (hEvent == NULL)
    {
        // No event => no way to notify. Roll back and disable.
        if (pRec != NULL) UnmapViewOfFile(pRec);
        if (hMap != NULL) CloseHandle(hMap);
        InterlockedExchange(&g_zombieBeaconState, ZB_Failed);
        return false;
    }

    // The mapping is optional: if it failed we still notify (event-only mode);
    // the consumer just won't get the HR payload.
    g_hZombieMap        = hMap;
    g_pZombieRec        = pRec;
    g_hZombieEvent      = hEvent;

    // Publish state LAST (release) so a spinning thread that observes ZB_Ready
    // is guaranteed to see the handles/record stored above.
    InterlockedExchange(&g_zombieBeaconState, ZB_Ready);
    return true;
}

void PublishZombieBeaconCore(HRESULT outerHr, HRESULT innerHr)
{
    if (!EnsureZombieBeacon()) return;

    if (g_pZombieRec != NULL)
    {
        g_pZombieRec->ProcessId = GetCurrentProcessId();
        g_pZombieRec->ThreadId  = GetCurrentThreadId();
        g_pZombieRec->TickCount = GetTickCount64();
        g_pZombieRec->OuterHr   = static_cast<LONG>(outerHr);
        g_pZombieRec->InnerHr   = static_cast<LONG>(innerHr);

        // Capture the render-thread stack. RtlCaptureStackBackTrace is
        // allocation-free, lock-free and needs no symbol handler, so it is safe
        // on this failure path. Addresses are absolute (this process); the
        // in-process consumer maps them to module+RVA for back-end symbolization.
        // NB: the top few frames are the beacon plumbing itself, and this is the
        // *zombify* stack (render loop), not the original failure site.
        PVOID frames[kMaxBeaconFrames] = { 0 };
        USHORT captured = RtlCaptureStackBackTrace(0, kMaxBeaconFrames, frames, NULL);
        g_pZombieRec->FrameCount = captured;
        for (DWORD i = 0; i < kMaxBeaconFrames; ++i)
        {
            g_pZombieRec->Frames[i] =
                (i < captured) ? static_cast<ULONGLONG>(reinterpret_cast<UINT_PTR>(frames[i])) : 0;
        }

        // Second stack: the ORIGIN failure stack (deep, root-cause), captured by
        // the instrumentation layer when the inner HR was first produced -- read
        // here from this (render) thread's TLS. May be empty if the failure path
        // did not flow through the instrumentation capture (e.g. some OOM paths).
        HRESULT originHr = S_OK;
        DWORD   originCount = 0;
        PVOID   originFrames[kMaxBeaconFrames] = { 0 };
        MilGetOriginFailure(&originHr, &originCount, originFrames, kMaxBeaconFrames);
        g_pZombieRec->OriginHr = static_cast<LONG>(originHr);
        g_pZombieRec->OriginFrameCount = originCount;
        for (DWORD i = 0; i < kMaxBeaconFrames; ++i)
        {
            g_pZombieRec->OriginFrames[i] =
                (i < originCount) ? static_cast<ULONGLONG>(reinterpret_cast<UINT_PTR>(originFrames[i])) : 0;
        }

        // Publish Sequence LAST so a polling reader never sees a torn record.
        InterlockedIncrement(&g_pZombieRec->Sequence);
    }

    SetEvent(g_hZombieEvent);
}

// Crash-proof public entry. No local C++ objects with destructors live here
// (required to use SEH cleanly). Any structured exception is swallowed; the
// beacon disables itself so a fault can never repeat.
void PublishZombieBeacon(HRESULT outerHr, HRESULT innerHr)
{
    __try
    {
        PublishZombieBeaconCore(outerHr, innerHr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        // Permanently disable, and release any thread spinning on ZB_Initializing
        // in case we faulted mid-initialization.
        InterlockedExchange(&g_zombieBeaconState, ZB_Failed);
    }
}

} // anonymous namespace


//+-----------------------------------------------------------------------
//
//  Member: 
//       CPartitionManager::ZombifyPartitionAndCompleteProcessing
//
//  Synopsis:  
//       Puts a partition into zombie state.
//
//------------------------------------------------------------------------
void
CPartitionManager::ZombifyPartitionAndCompleteProcessing(
    __in_ecount(1) Partition *pPartition,
    HRESULT hrFailureCode
    )
{
    // This routine should be called from worker thread.
    Assert(CurrentThreadIsWorkerThread());

    //
    // We only return OOM or OOVM back to through the back channel.
    // For all other failures, just return a generic render thread failure
    // failure since we don't want to give out the details
    // for security reasons.
    //
    if (hrFailureCode == D3DERR_OUTOFVIDEOMEMORY)
    {
        pPartition->m_hrZombieNotificationFailureReason = D3DERR_OUTOFVIDEOMEMORY;
    }
    else if (IsOOM(hrFailureCode))
    {
        pPartition->m_hrZombieNotificationFailureReason = E_OUTOFMEMORY;
    }
    else
    {
        //
        // Note: This failure is not as a result in a problem in this code, something
        //       happened in the render thread that resulted in us zombifying the 
        //       partition. Look at stack backtrace capture to determine the root
        //       cause of the failure.
        // 
        MilUnexpectedError(hrFailureCode, TEXT("The render thread failed unexpectedly."));

        pPartition->m_hrZombieNotificationFailureReason = WGXERR_UCE_RENDERTHREADFAILURE;
    }

    SetPartitionState(
        pPartition,
        PartitionZombifyClearFlags,
        PartitionZombifySetFlags
        );

    //
    // SPIKE: fire the out-of-band zombie beacon. Best-effort and crash-proof --
    // it can never throw or fault into the render thread (see PublishZombieBeacon).
    // outer = laundered code the managed back-channel would surface;
    // inner = the real root-cause HRESULT, which is otherwise dropped here.
    //
    PublishZombieBeacon(pPartition->m_hrZombieNotificationFailureReason, hrFailureCode);
}

//+-----------------------------------------------------------------------
//
//  Member:
//      CPartitionManager::SetPartitionState
//
//  Synopsis:
//      Private helper to change partition state.
//      Sets and/or resets required flags, then includes or excludes
//      the partition to/from partition list in correspondence with
//      partition state.
//
//------------------------------------------------------------------------
void
CPartitionManager::SetPartitionState(
    __inout_ecount(1) Partition * pPartition,
    PartitionState flagsToClear,
    PartitionState flagsToSet
    )
{
    Lock();

#if ENABLE_PARTITION_MANAGER_LOG
    pPartition->AddRef(); // keep the partition alive if dequeuing releases the last reference
#endif /* ENABLE_PARTITION_MANAGER_LOG */

    pPartition->ClearStateFlags(flagsToClear);
    pPartition->SetStateFlags(flagsToSet);

    if (pPartition->NeedsAttention())
    {
        if (!pPartition->IsEnqueued())
        {
            pPartition->AddRef();
            InsertTailList(&m_PartitionList, pPartition);
            pPartition->SetStateFlags(PartitionIsEnqueued);

#if ENABLE_PARTITION_MANAGER_LOG
            LogEvent(PartitionManagerEvent::EnqueuedPartition, static_cast<DWORD>(reinterpret_cast<UINT_PTR>(pPartition)));
#endif /* ENABLE_PARTITION_MANAGER_LOG */
        }
    }
    else
    {
        if (pPartition->IsEnqueued())
        {
            pPartition->ClearStateFlags(PartitionIsEnqueued);
            RemoveEntryList(pPartition);
            pPartition->Release();

#if ENABLE_PARTITION_MANAGER_LOG
            LogEvent(PartitionManagerEvent::DequeuedPartition, static_cast<DWORD>(reinterpret_cast<UINT_PTR>(pPartition)));
#endif /* ENABLE_PARTITION_MANAGER_LOG */
        }
    }

#if ENABLE_PARTITION_MANAGER_LOG
    LogEvent(PartitionManagerEvent::EffectiveFlags, static_cast<DWORD>(pPartition->m_state));
    pPartition->Release(); // release the reference acquired at the beginning of this method
#endif /* ENABLE_PARTITION_MANAGER_LOG */

    Unlock();
}


//+-----------------------------------------------------------------------
//
//  Member:
//      CPartitionManager::ActivateDeferredPartitions 
//
//  Synopsis:
//      Start processing new frame.
//      In other words, declare timeout passed so that partitions
//      marked with PartitionNeedsDeferredPass obtain
//      PartitionNeedsCompositionPass flag.
//
//------------------------------------------------------------------------
void
CPartitionManager::ActivateDeferredPartitions(
    PartitionState flags
    )
{
    Lock();
    
    for (LIST_ENTRY *p = m_PartitionList.Flink; p != &m_PartitionList; p = p->Flink)
    {
        Partition *pPartition = static_cast<Partition*>(p);

        if(pPartition->IsBeingProcessed())
            continue;

        if (pPartition->HasAnyFlag(flags))
        {
            pPartition->SetStateFlags(PartitionNeedsRender);
        }
    }

    Unlock();
}


//+-----------------------------------------------------------------------
//
//  Member:
//      CPartitionManager::HandleZombiePartition
//
//  Synopsis:
//      Attempts to perform pending zombie notifications
//
//------------------------------------------------------------------------

void
CPartitionManager::HandleZombiePartition(
    __in_ecount(1) Partition *pPartition
    )
{
    Assert(pPartition->NeedsZombieNotification());

    //
    // We will keep attempting to send zombie notifications until we succeed.
    // 
    // If this happens, we will remove the last flags hinting that the partition
    // needs partition manager's attention which will make SetPartitionState
    // release it and remove it from the partitions list.
    //

    PartitionState flagsToClear = SUCCEEDED(pPartition->NotifyPartitionIsZombie())
        ? PartitionNeedsAttention
        : PartitionIsBeingProcessed;

    SetPartitionState(
        pPartition,
        flagsToClear,
        PartitionStateNull // flagsToSet
        );
}


//
// Move everything from the pending list to the ready list. Mark everything
// moved as PartitionReady
//

VOID CPartitionManager::ReleasePartitions()
{
    Lock();
    
    while (!IsListEmpty(&m_PartitionList))
    {
        Partition *p = static_cast<Partition*>(RemoveHeadList(&m_PartitionList));
        p->Release();
    }

    Unlock();
}

#if DBG_ANALYSIS
//+-----------------------------------------------------------------------------
//
//    Member:
//        CPartitionManager::CurrentThreadIsWorkerThread
//
//    Synopsis:
//        Checks whether the method is called from worker thread.
//
//------------------------------------------------------------------------------
bool
CPartitionManager::CurrentThreadIsWorkerThread()
{
    DWORD dwTid = GetCurrentThreadId();
    bool fReply = false;

    Lock();
    for (UINT i = 0, n = m_rgpThread.GetCount(); i < n; i++)
    {
        const CPartitionThread *pThread = m_rgpThread[i];
        if (pThread && pThread->GetThreadId() == dwTid)
        {
            fReply = true;
            break;
        }
    }
    Unlock();

    return fReply;
}
#endif //DBG_ANALYSIS

//+-----------------------------------------------------------------------------
//
//    Member:
//        CPartitionManager::StopWorkerThreads
//
//    Synopsis:
//        Shuts down all the worker threads.
//
//------------------------------------------------------------------------------

void
CPartitionManager::StopWorkerThreads()
{
    HANDLE hWorkerThread = INVALID_HANDLE_VALUE;

    {
        //
        // Set the shutdown flag and determine if we have to wait for threads
        // to shut down. Do this under the critical section so that we don't
        // have threading problems with CreateWorkerThread().
        //
        
        Lock();
        
        //
        // Flag that we're shutting down.
        //
        
        m_fShutdown = true;
            
        //
        // Build the list of thread handles which will be used later to wait
        // for the threads to shut down. We need to do it here, because each 
        // thread will delete its entry before exiting.
        //
        // This logic currently supports at
        //  most one worker thread. Locking and special logic will need to
        //  be added to support multiple worker threads.
        //

        Assert(m_rgpThread.GetCount() <= 1);

        if (m_rgpThread.GetCount() == 1) 
        {
            hWorkerThread = m_rgpThread[0]->GetHandle();
        }
        
        Unlock();
    }

    //
    // Trigger the worker threads to wake on the next heartbeat and shutdown.
    //    
    
    SetEvent(m_hevWork);
    
    //
    // Wait for the threads to shut down outside of the critical section. If
    // we held the critical section for this wait, we'd deadlock on the 
    // worker threads which are also taking the CS.
    //
    
    if (hWorkerThread != INVALID_HANDLE_VALUE)
    {
        ::WaitForSingleObject(hWorkerThread, INFINITE);

        ::CloseHandle(hWorkerThread);
    }
    
    //
    // Flag that we're done shutting down.
    //
    
    m_fShutdown = false;
    
    Assert(m_rgpThread.GetCount() == 0);
}


//+-----------------------------------------------------------------------------
//
//    Member:
//        CPartitionManager::Shutdown
//
//    Synopsis:
//        Shutdown the partition manager and all the worker threads.
//
//------------------------------------------------------------------------------

void 
CPartitionManager::Shutdown()
{
    // Stop all the worker threads
    StopWorkerThreads();

    // Clean up the partitions
    ReleasePartitions();
    SAFE_DELETE(g_pMediaControl);
}


//+-----------------------------------------------------------------------
//
//  Member:
//      CPartitionManager::GetWork 
//
//  Synopsis:
//      Waits for working item, retrieves a partition that needs
//      composition pass or presenting.
//
//------------------------------------------------------------------------
WorkType
CPartitionManager::GetWork(
    __deref_out_ecount(1) Partition **ppPartition
    )
{
    *ppPartition = NULL;
    WorkType workType = WorkType_None;

    //
    // Set the state of m_hevWork to nonsignaled.
    // Do it before inspecting partition list so that
    // if the work will arrive during this procedure
    // it would not be missed.
    //
    ResetEvent(m_hevWork);


    while (!m_fShutdown)
    {
        Partition *pPartitionToRender = NULL;
        Partition *pPartitionToPresent = NULL;
        Partition *pPartitionToZombie = NULL;
        bool fNeedsBatchProcessing = false;
        bool fNeedsCompositionPass = false;

        //
        // Look thru partition list.
        //

        Lock();
        for (LIST_ENTRY *p = m_PartitionList.Flink; p != &m_PartitionList; p = p->Flink)
        {
            Partition *pPartition = static_cast<Partition*>(p);

            //
            // If this partition is already processed by another thread,
            // don't touch it.
            //
            if (pPartition->IsBeingProcessed())
                continue;

            if (pPartition->NeedsPresent())
            {
                // this partition is needs presenting that should
                // be done before executing rendering requests
                if (pPartitionToPresent == NULL)
                    pPartitionToPresent = pPartition;
            }
            else if (pPartition->NeedsRender())
            {
                // this partition is ready for rendering
                if (pPartitionToRender == NULL)
                    pPartitionToRender = pPartition;
            }
            else if (pPartition->NeedsBatchProcessing())
            {
                // partition has no immediate work to do, but
                // has queued batch processing request
                fNeedsBatchProcessing = true;
            }
            else if (pPartition->NeedsCompositionPass())
            {
                // partition has no immediate work to do, but
                // has queued composition pass request
                fNeedsCompositionPass = true;
            }
            else if (pPartition->NeedsZombieNotification())
            {
                // partition has been zombied, we need to send the notification to the UI thread
                if (pPartitionToZombie == NULL) 
                {
                    pPartitionToZombie = pPartition;
                }
            }
            else
            {
                AssertMsg(false, "Partition stays under manager's attention without reason.");
            }
        }

        // Choose the work. We want to handle the zombie partitions first,
        // then process partitions that need to render and finally present.
        if (pPartitionToZombie != NULL) 
        {
            pPartitionToZombie->SetStateFlags(PartitionIsBeingProcessed);

            *ppPartition = pPartitionToZombie;
            workType = WorkType_Zombie;
        }
        else if (pPartitionToRender)
        {
            //
            // Clear all flags related to rendering requests
            // before rendering is actually done, so that if new job will
            // appear during processing it would not be missed.
            //
            pPartitionToRender->ClearStateFlags(PartitionRenderClearFlags);

            pPartitionToRender->SetStateFlags(PartitionIsBeingProcessed);
            *ppPartition = pPartitionToRender;
            workType = WorkType_Render;
        }
        else if (pPartitionToPresent)
        {
            pPartitionToPresent->ClearStateFlags(PartitionNeedsPresent);

            pPartitionToPresent->SetStateFlags(PartitionIsBeingProcessed);
            *ppPartition = pPartitionToPresent;
            workType = WorkType_Present;
        }

        // Now we have PartitionIsBeingProcessed flag set so we can unlock.
        Unlock();

        // If we have found the work then we are done
        if (*ppPartition != NULL)
            break;

        //
        // There is no immediate work to do but there might be deferred requests.
        // Process throttling in accordance with given throttling mode.
        //

        //
        // For sleep-throttled thread, we handle requests ASAP but
        // take care of possible forever loop. The latter might appear
        // if during rendering pass ScheduleCompositionPass is called
        // thus causing another rendering pass. 
        // 

        if (fNeedsBatchProcessing)
        {
            ActivateDeferredPartitions(PartitionNeedsBatchProcessing);
        }
        else
        {
            DWORD dwTimeout = fNeedsCompositionPass ? 16 : INFINITE;
            WaitForSingleObject(m_hevWork, dwTimeout);

            //
            // Activate deferred partitions.
            // DO NOT check for WAIT_TIMEOUT result from WaitForSingleObject().
            // The frequency of scheduling events may be high
            // so that we'll never get WAIT_TIMEOUT.
            //
            ActivateDeferredPartitions(PartitionNeedsCompositionPass);
        }

    }

    return workType;
}

//+-----------------------------------------------------------------------
//
//  Member: CPartitionManager::ThreadStopped
//
//  Synopsis:  Called by each worker thread as it exits to
//             notify the manager it is stopping
//
//------------------------------------------------------------------------
void CPartitionManager::ThreadStopped(CPartitionThread *pThread)
{
    Lock();
    
    Verify(m_rgpThread.Remove(pThread));

    delete pThread;
    
    Unlock();
}

//+-----------------------------------------------------------------------------
//
//    Function:
//        UpdateSchedulerSettings
//
//    Synopsis:
//        Causes a scheduler type change. This will trigger shutdown of any 
//        existing worker threads.  Scheduler will then be re-created and 
//        new worker threads will be started.
//
//------------------------------------------------------------------------------

HRESULT CPartitionManager::UpdateSchedulerSettings(
    int nPriority
    )
{
    HRESULT hr = S_OK;
    CGuard<CCriticalSection> oGuard(g_csCompositionEngine);

    if (GetWorkerThreadPriority() != nPriority) 
    {
        C_ASSERT(NUM_WORKER_THREADS == 1);

        Assert(GetWorkerThreadCount() == 0);
        
        if (m_hevWork != NULL)
        {
            //
            // Stop the worker threads and clean up scheduler related resources.
            //
            
            StopWorkerThreads();
            
            ReleaseSchedulerResources();
        }

        //
        // Create the work event.
        //
        IFCW32(m_hevWork = CreateEvent(NULL, FALSE, FALSE, NULL));

        //
        // Put event handle in array for waiting
        //
        m_rgEvents[m_cEvents++] = m_hevWork;
        m_hevBeat = NULL;

        IFC(CreateWorkerThread(nPriority));
    }

Cleanup:
    RRETURN(hr);
}



