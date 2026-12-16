#include "NiObjectGarbage.hpp"

// GAME - 0xC45830
void NiObjectGarbage::Add(NiRefObject* apObject) {
	CdeclCall(0xC45830, apObject);
}
