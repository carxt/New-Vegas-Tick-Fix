#include "GeometryPrecacheQueue.hpp"
#include "Game/Bethesda/TESMain.hpp"
#include "Game/Bethesda/NiObjectGarbage.hpp"
#include "Game/Gamebryo/NiDX9Renderer.hpp"

#define DEBUG_PRINTS 0

#if DEBUG_PRINTS
#define DEBUG_MSG(...) _MESSAGE(__VA_ARGS__)
#else
#define DEBUG_MSG(...) __noop(__VA_ARGS__)
#endif

std::atomic_bool									GeometryPrecacheQueue::bIsProcessing = false;
SRWLOCK												GeometryPrecacheQueue::kQueueLock = SRWLOCK_INIT;
std::vector<GeometryPrecacheQueue::QueuedObject>    GeometryPrecacheQueue::kQueue;
HANDLE 												GeometryPrecacheQueue::hPrecacheThread;
DWORD 												GeometryPrecacheQueue::dwPrecacheThreadID;
HANDLE												GeometryPrecacheQueue::hTaskEvent;
HANDLE												GeometryPrecacheQueue::hPauseEvent;

NiObject* __fastcall GetModelData(const NiObject* apGeometry) {
	return ThisCall<NiObject*>(0x5495F0, apGeometry);
}

const char* __fastcall GetGeometryName(const NiObject* apGeometry) {
	return *ThisCall<const char**>(0x413F40, apGeometry);
}

void __fastcall AddObjectToGarbage(NiObject* apObject) {
	if (apObject->GetRefCount() <= 1) {
		if (apObject->IsGeometry()) {
			DEBUG_MSG("Trashing %p %s", apObject, GetGeometryName(apObject));
		}
		NiObjectGarbage::Add(apObject);
	}
}

static HookUtils::VirtFuncDetour kPrecacheGeometryDetour;
bool __fastcall PrecacheGeometry_ST(NiDX9Renderer* apThis, NiObject* apGeometry, uint32_t auiBonesPerPartition, uint32_t auiBonesPerVertex, NiD3DShaderDeclaration* apShaderDeclaration) {
	return ThisCall<bool>(kPrecacheGeometryDetour, apThis, apGeometry, auiBonesPerPartition, auiBonesPerVertex, apShaderDeclaration);
}

static HookUtils::VirtFuncDetour kPurgeGeometryDataDetour;
void GeometryPrecacheQueue::PurgeGeometryData(NiObject* apGeomData) {
	const DWORD dwThreadID = GetCurrentThreadId();
	if (bIsProcessing) [[unlikely]] {
		DEBUG_MSG("[ %08X ] Purging geometry data %p while processing queue", dwThreadID, apGeomData);
	}

	AcquireSRWLockExclusive(&kQueueLock);
	const uint32_t uiQueueSize = kQueue.size();
	for (uint32_t i = 0; i < uiQueueSize; ++i) {
		QueuedObject& rObject = kQueue[i];
		if (rObject.spGeometryData == apGeomData) {
			DEBUG_MSG("[ %08X ] Purging geometry data %p for \"%s\" from queue", dwThreadID, apGeomData, GetGeometryName(rObject.spGeometry));
			AddObjectToGarbage(rObject.spGeometry);
			AddObjectToGarbage(rObject.spGeometryData);
			rObject.spGeometry = nullptr;
			rObject.spGeometryData = nullptr;
			rObject = std::move(kQueue.back());
			kQueue.pop_back();
			break;
		}
	}
	ReleaseSRWLockExclusive(&kQueueLock);
	ThisCall(kPurgeGeometryDataDetour, this, apGeomData);
}

bool GeometryPrecacheQueue::PrecacheGeometry_MT(NiObject* apGeometry, uint32_t auiBonesPerPartition, uint32_t auiBonesPerVertex, NiD3DShaderDeclaration* apShaderDeclaration) {
	if (!apGeometry || !apGeometry->IsTriBasedGeometry()) [[unlikely]]
		return false;

	constexpr uint32_t IMMEDIATE_FLAG_BIT = 31;

	const DWORD dwThreadID = GetCurrentThreadId();
#if 1
	const bool bIsForcedImmediate = _bittestandreset(&reinterpret_cast<LONG&>(auiBonesPerPartition), IMMEDIATE_FLAG_BIT);
	if (bIsForcedImmediate || dwThreadID == TESMain::GetSingleton()->uiMainThreadID) [[unlikely]] {
		if (bIsForcedImmediate) {
			DEBUG_MSG("[ %08X ] Forcibly pre-caching geometry \"%s\" with data %p on current thread", dwThreadID, GetGeometryName(apGeometry), GetModelData(apGeometry));
		}
		else {
			DEBUG_MSG("[ %08X ] Pre-caching geometry \"%s\" with data %p on main thread", dwThreadID, GetGeometryName(apGeometry), GetModelData(apGeometry));
		}
		return PrecacheGeometry_ST(this, apGeometry, auiBonesPerPartition, auiBonesPerVertex, apShaderDeclaration);
	}
#endif

	AcquireSRWLockExclusive(&kQueueLock);
	DEBUG_MSG("[ %08X ] Queuing geometry \"%s\" with data %p for precaching", dwThreadID, GetGeometryName(apGeometry), GetModelData(apGeometry));
	kQueue.emplace_back(apGeometry, GetModelData(apGeometry), auiBonesPerPartition, auiBonesPerVertex, apShaderDeclaration);
	ReleaseSRWLockExclusive(&kQueueLock);

	SetEvent(hTaskEvent);
	return true;
}

SPEC_NAKED void __fastcall PerformPrecache_ST(NiDX9Renderer* apThis) {
	__asm {
		sub		esp, 0x24
		push	ebx
		push	ebp
		mov		eax, 0xE74125
		jmp		eax
	}
}

void GeometryPrecacheQueue::PerformPrecache_MT() {
	const DWORD dwThreadID = GetCurrentThreadId();
#if 1
	if (dwThreadID == TESMain::GetSingleton()->uiMainThreadID) {
		const bool bLocked = TryLockRenderer();
		if (bLocked) {
			PerformPrecache_ST(this);
			UnlockRenderer();
			return;
		}
		else {
			DEBUG_MSG("[ %08X ] Main thread failed to lock renderer for precaching", dwThreadID);
		}
	}
#endif
	SetEvent(hTaskEvent);
}

// Runs after the frame has been rendered - this is where we can do our precaching
static HookUtils::CallDetour kUnlockRendererDetour;
void GeometryPrecacheQueue::StartProcessing() {
	ThisCall(kUnlockRendererDetour, this);
	SetEvent(hPauseEvent);
}

// Runs before the frame is rendered - we cannot do precaching while the frame is being rendered
static HookUtils::CallDetour kLockRendererDetour;
void GeometryPrecacheQueue::StopProcessing() {
	ResetEvent(hPauseEvent);
	ThisCall(kLockRendererDetour, this);
}

void GeometryPrecacheQueue::ProcessQueue() {
	NiDX9Renderer* pRenderer = NiDX9Renderer::GetSingleton();

	AcquireSRWLockShared(&kQueueLock);
	const uint32_t uiQueueSize = kQueue.size();
	ReleaseSRWLockShared(&kQueueLock);

	bool bIsEmpty = uiQueueSize == 0;

	BSScrapVector<NiPointer<NiObject>> kActiveObjects;
	if (uiQueueSize) {
		kActiveObjects.reserve(uiQueueSize);
		DEBUG_MSG("\n[ %08X ] Pre-caching %i objects in queue", dwPrecacheThreadID, uiQueueSize);
	}

	while (!bIsEmpty && WaitForSingleObject(hPauseEvent, INFINITE) == WAIT_OBJECT_0) {
		bIsProcessing = true;
		AcquireSRWLockExclusive(&kQueueLock);
		if (!kQueue.empty()) {
			const QueuedObject rObject = std::move(kQueue.back());
			kQueue.pop_back();
			ReleaseSRWLockExclusive(&kQueueLock);

			ASSUME_ASSERT(rObject.spGeometry);
			ASSUME_ASSERT(rObject.spGeometry->IsGeometry());
			ASSUME_ASSERT(rObject.spGeometryData);

			kActiveObjects.push_back(rObject.spGeometry);

			DEBUG_MSG("[ %08X ] Pre-caching geometry \"%s\" with data %p", dwPrecacheThreadID, GetGeometryName(rObject.spGeometry), rObject.spGeometryData);

			PrecacheGeometry_ST(pRenderer, rObject.spGeometry, rObject.uiBonesPerPartition, rObject.uiBonesPerVertex, rObject.pShaderDeclaration);
		}
		else {
			ReleaseSRWLockExclusive(&kQueueLock);
		}
		bIsEmpty = kQueue.empty();
	}

	if (InterlockedCompareExchange(&pRenderer->uiPrePackObjectCount, 0, 0) && WaitForSingleObject(hPauseEvent, INFINITE) == WAIT_OBJECT_0) {
		DEBUG_MSG("\n[ %08X ] Pre-caching %i objects in pre-pack list", dwPrecacheThreadID, pRenderer->uiPrePackObjectCount);
		PerformPrecache_ST(pRenderer);
	}

	for (auto& rObject : kActiveObjects) {
		AddObjectToGarbage(rObject);
	}

	bIsProcessing = false;
}

DWORD __stdcall GeometryPrecacheQueue::ThreadProc(LPVOID lpThreadParameter) {
	while (true) {
		WaitForSingleObject(hPauseEvent, INFINITE);

		WaitForSingleObject(hTaskEvent, INFINITE);

		ProcessQueue();
	}

	return 0;
}

HookUtils::CallDetour kShaderInitDetour;
void GeometryPrecacheQueue::InitializeThread() {
	CdeclCall(kShaderInitDetour);
	hTaskEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
	hPauseEvent = CreateEvent(nullptr, TRUE, TRUE, nullptr); 

	hPrecacheThread = CreateThread(nullptr, 0x10000, ThreadProc, nullptr, 0, &dwPrecacheThreadID);
	if (hPrecacheThread) [[likely]] {
		wchar_t cThreadName[32];
		_snwprintf_s(cThreadName, sizeof(cThreadName), L"[NVTF] Geometry Precache Queue");
		SetThreadDescription(hPrecacheThread, cThreadName);
	}
	else [[unlikely]] {
		assert(false);

		if (hTaskEvent) {
			CloseHandle(hTaskEvent);
			hTaskEvent = nullptr;
		}

		if (hPauseEvent) {
			CloseHandle(hPauseEvent);
			hPauseEvent = nullptr;
		}
	}
}

void GeometryPrecacheQueue::InitHooks() {
	kShaderInitDetour.ReplaceCall(0x86B066, InitializeThread);

	kPrecacheGeometryDetour.ReplaceVirtualFunc(0x10EE5A8, &PrecacheGeometry_MT);
	HookUtils::WriteRelJump(0xE74120, &PerformPrecache_MT);

	kPurgeGeometryDataDetour.ReplaceVirtualFunc(0x10EE5AC, &PurgeGeometryData);

	kLockRendererDetour.ReplaceCall(0x86FF94, &StopProcessing);
	kUnlockRendererDetour.ReplaceCall(0x870594, &StartProcessing);
}

GeometryPrecacheQueue::QueuedObject::~QueuedObject() {
	AddObjectToGarbage(spGeometry);
	AddObjectToGarbage(spGeometryData);
}
