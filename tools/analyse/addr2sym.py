"""Function and line of offsets in the add-on, from its PDB (Windows dbghelp).

Usage: python addr2sym.py path/to/urti.addon64 0x2f397 [0x... ...]
Offsets as the crash log prints them (urti.addon64+0x...).
"""
import ctypes
import ctypes.wintypes as wt
import os
import sys


class SYMBOL_INFO(ctypes.Structure):
    _fields_ = [('SizeOfStruct', wt.ULONG), ('TypeIndex', wt.ULONG), ('Reserved', ctypes.c_ulonglong * 2), ('Index', wt.ULONG), ('Size', wt.ULONG),
                ('ModBase', ctypes.c_ulonglong), ('Flags', wt.ULONG), ('Value', ctypes.c_ulonglong), ('Address', ctypes.c_ulonglong), ('Register', wt.ULONG),
                ('Scope', wt.ULONG), ('Tag', wt.ULONG), ('NameLen', wt.ULONG), ('MaxNameLen', wt.ULONG), ('Name', ctypes.c_char * 512)]


class IMAGEHLP_LINE64(ctypes.Structure):
    _fields_ = [('SizeOfStruct', wt.DWORD), ('Key', ctypes.c_void_p), ('LineNumber', wt.DWORD), ('FileName', ctypes.c_char_p), ('Address', ctypes.c_ulonglong)]


def main():
    module = os.path.abspath(sys.argv[1])
    dbg = ctypes.WinDLL('dbghelp.dll')
    proc = wt.HANDLE(0x1234)
    dbg.SymSetOptions(0x2 | 0x10)  # undecorated names, load lines
    dbg.SymInitialize(proc, os.path.dirname(module).encode(), False)
    dbg.SymLoadModuleEx.restype = ctypes.c_ulonglong
    base = 0x10000000
    dbg.SymLoadModuleEx(proc, None, module.encode(), None, ctypes.c_ulonglong(base), 0x4000000, None, 0)
    for text in sys.argv[2:]:
        addr = base + int(text, 16)
        sym = SYMBOL_INFO()
        sym.SizeOfStruct = 88
        sym.MaxNameLen = 500
        disp = ctypes.c_ulonglong(0)
        name = sym.Name.decode() if dbg.SymFromAddr(proc, ctypes.c_ulonglong(addr), ctypes.byref(disp), ctypes.byref(sym)) else '?'
        line = IMAGEHLP_LINE64()
        line.SizeOfStruct = ctypes.sizeof(IMAGEHLP_LINE64)
        d32 = wt.DWORD(0)
        where = f'{line.FileName.decode()}:{line.LineNumber}' if dbg.SymGetLineFromAddr64(proc, ctypes.c_ulonglong(addr), ctypes.byref(d32), ctypes.byref(line)) else ''
        print(f'{text}: {name}+0x{disp.value:x} {where}')


if __name__ == '__main__':
    main()
