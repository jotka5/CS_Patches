#include "main.h"

extern void PatchLog(const char *fmt, ...);

extern "C" BOOL WINAPI GetCharABCWidthsW_Hooked(void *pThis, HDC hdc, UINT wFirst, UINT wLast, LPABC lpABC)
{
	{
		static int calls = 0;
		if (calls < 3)
			PatchLog("abc hook %d pThis=%p hdc=%p", ++calls, pThis, (void *)hdc);
	}

	BOOL bRet = GetCharABCWidthsW(hdc, wFirst, wLast, lpABC);

	lpABC->abcA = lpABC->abcA - *(int *)((BYTE *)pThis + 632);
	lpABC->abcB = lpABC->abcB + *(int *)((BYTE *)pThis + 48) + *(int *)((BYTE *)pThis + 632) * 2;
	lpABC->abcC = lpABC->abcC - *(int *)((BYTE *)pThis + 48) - *(int *)((BYTE *)pThis + 632);

	return bRet;
}

// naked trampoline: the call site is "call [GetCharABCWidthsW]"; we patch it to
// "call Helper". Helper duplicates the return address, stores ebp in the slot
// that becomes the first argument and jumps to the hook through a pointer, so
// the assembler never has to know the decorated (stdcall) symbol name.
extern "C" void *g_qtr3AbcHookTarget = (void *)&GetCharABCWidthsW_Hooked;

extern "C" __attribute__((naked)) void GetCharABCWidthsW_Helper()
{
	__asm__ __volatile__(
		"pushl (%esp)\n\t"
		"movl %ebp, 4(%esp)\n\t"
		"jmp *_g_qtr3AbcHookTarget\n\t"
	);
}

void SymbolsViewFix()
{
	BYTE *pCall = (BYTE *)offset.FindPattern("\xFF\x15\xFF\xFF\xFF\xFF\x85\xC0\x74\x20", "xx????xxxx", offset.HwBase, offset.HwEnd, 0);
	
	if (pCall)
	{
		DWORD dwOldProt;
		VirtualProtect(pCall, 6, PAGE_EXECUTE_READWRITE, &dwOldProt);
		*pCall = 0xE8;
		*(LONG *)(pCall + 1) = (LONG)&GetCharABCWidthsW_Helper - ((LONG)pCall + 5);
		*(pCall + 5) = 0x90;
		VirtualProtect(pCall, 6, dwOldProt, &dwOldProt);
	}
}
