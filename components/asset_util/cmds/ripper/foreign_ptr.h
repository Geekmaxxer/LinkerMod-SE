#pragma once
#include <WTypes.h>
#include <iostream>

template<typename T>
class ForeignPointer
{
private:
	T content;
public:
	T* pAddress;

	bool operator==(void* address) { return pAddress == address; }

	T operator*(void) const;
	T operator[](int index) const;
	T* operator->(void) const;

	ForeignPointer(void) {}
	ForeignPointer(T* address) : pAddress(address) {}
	~ForeignPointer(void) {}
};

#include "process_info.h"
