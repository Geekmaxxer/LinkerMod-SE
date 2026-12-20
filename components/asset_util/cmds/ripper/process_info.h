/*
	This header file contains the structure offsets struct, system initializers / destructors, and other process info that is relevent to only the ripper command and not asset_util as a whole
*/

#pragma once
#include "../../sys/process.h"
#include "db_registry.h"
#include "foreign_ptr.h"

#include "dvar.h"

struct ProcessInfo
{
	HANDLE handle;
	processId_t pid;

	ForeignPointer<unsigned __int16> db_hashTable;
	ForeignPointer<XAssetEntryPoolEntry> db_assetEntryPool;
	ForeignPointer<XZoneName> db_zoneNames;

	ForeignPointer<dvar_s*> cl_ingame;

	bool IsRunning(void);
};

extern ProcessInfo g_process;

int ProcessInfo_Init(processId_t pid);
void ProcessInfo_Free(void);

template<typename T>
inline T ForeignPointer<T>::operator*(void) const
{
	T out;
	SIZE_T numofbytesread = 0;
	ReadProcessMemory(g_process.handle, pAddress, &out, sizeof(T), &numofbytesread);
	return out;
}

template<typename T>
inline T ForeignPointer<T>::operator[](int index) const
{
	T out;
	SIZE_T numofbytesread = 0;
	ReadProcessMemory(g_process.handle, pAddress + index, &out, sizeof(T), &numofbytesread);
	return out;
}

template<typename T>
inline T* ForeignPointer<T>::operator->(void) const
{
	SIZE_T numofbytesread;
	ReadProcessMemory(g_process.handle, (void*)pAddress, (void*)&content, sizeof(T), &numofbytesread);
	return (T*)&content;
}
