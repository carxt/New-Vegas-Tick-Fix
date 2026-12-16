#pragma once

#include "Game/Gamebryo/NiObject.hpp"
#include "Game/Gamebryo/NiDX9Renderer.hpp"
#include <vector>
#include <atomic>

#include <shared/BSMemory/BSScrapMemory.hpp>
template<class T>
using BSScrapVector = std::vector<T, BSScrapAllocator<T>>;

class NiD3DShaderDeclaration;
class NiNode;

class GeometryPrecacheQueue : public NiDX9Renderer {
private:
	struct QueuedObject {
		~QueuedObject();

		NiPointer<NiObject>		spGeometry;
		NiPointer<NiObject>		spGeometryData;
		uint32_t				uiBonesPerPartition = 0;
		uint32_t				uiBonesPerVertex	= 0;
		NiD3DShaderDeclaration* pShaderDeclaration	= nullptr;
	};

	static HANDLE hTaskEvent;
	static HANDLE hPauseEvent;

	static std::atomic_bool							bIsProcessing;
	static SRWLOCK									kQueueLock;
	static std::vector<QueuedObject>				kQueue;
	static HANDLE 									hPrecacheThread;
	static DWORD 									dwPrecacheThreadID;

	void PurgeGeometryData(NiObject* apGeomData);
	bool PrecacheGeometry_MT(NiObject* apGeometry, uint32_t auiBonesPerPartition, uint32_t auiBonesPerVertex, NiD3DShaderDeclaration* apShaderDeclaration);
	void PerformPrecache_MT();

	void StartProcessing();
	void StopProcessing();

	static void ProcessQueue();
	static DWORD __stdcall ThreadProc(LPVOID lpThreadParameter);
	static void InitializeThread();

public:
	static void InitHooks();
};