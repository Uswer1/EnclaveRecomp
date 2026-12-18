/* win32.h -- Win32 compatibility surface for the Enclave static recompilation.
 *
 * Portable C99, no external libraries.  Compiles for
 *   - aarch64-linux-android (NDK clang, -ffreestanding),
 *   - x86-64 Windows (NDK clang --target=x86_64-pc-windows-msvc, freestanding,
 *     no CRT) for host testing.
 *
 * ---------------------------------------------------------------------------
 * CALLING CONVENTION CONTRACT  (fixed by the translator, do not change)
 * ---------------------------------------------------------------------------
 * The recompiler translates a guest `call Import` into
 *
 *     SREC_CALL_NATIVE(cpu, <guest return addr>, win_<dll>_<name>);
 *
 * which pushes the guest return address on the guest stack and then calls the
 * stub with a single argument, the guest CPU state.  On entry:
 *
 *     [cpu->esp + 0]  = guest return address
 *     [cpu->esp + 4]  = argument 0   (first argument of the Win32 function)
 *     [cpu->esp + 8]  = argument 1
 *     ...
 *
 * Every stub therefore must, in this order:
 *   1. read its arguments from cpu->esp (see WIN_BEGIN/WA in win32_internal.h),
 *   2. put the return value in cpu->eax (32-bit),
 *   3. remove the arguments *and* the return address from the stack, because
 *      every imported Win32 entry point is a stdcall callee that pops its own
 *      arguments (WEND/WRET do this: cpu->esp = esp_entry + 4 + 4*nargs),
 *   4. set cpu->pc to the return address it just popped,
 *   5. return normally.  A stub must NEVER call srec_dispatch(): the direct
 *      caller continues in-line after the SREC_CALL_NATIVE.
 *
 * If the port instead routes an import through a *guest-address trampoline*
 * (needed when the guest reaches the import through `call [IAT]`, i.e. by an
 * indirect dispatch), the trampoline is responsible for continuing:
 *
 *     void f_import_N(cpu_t *cpu) {
 *       win_kernel32_CreateFileA(cpu);
 *       if (cpu->halt) return;
 *       srec_dispatch(cpu);       ... not needed: the stub already set pc
 *     }
 *
 * Setting cpu->pc in the stub is what makes both invocation styles work: the
 * direct path ignores pc (it continues in-line) and the trampoline path uses
 * `srec_dispatch(cpu)` to resume at the popped return address.
 *
 * A stub that changes the control flow of the *caller* can signal a fault by
 * setting cpu->halt = 1 (e.g. ExitProcess).
 *
 * Symbol naming is produced by srec.py::_bind_imports:
 *
 *     dll  = "<module>".lower().split(".")[0]          -> kernel32, user32, ...
 *     name = imported_name or "ord_<ordinal>"
 *     name = name.replace("@","_").replace("?","_").replace("$","_")
 *     stub = "win_" + dll + "_" + name
 * ---------------------------------------------------------------------------
 */
#ifndef WIN32_H
#define WIN32_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The recompiler CPU record (srec.h) -- only ever touched through a pointer
 * here, so this header stays standalone. */
struct cpu;

/* ====================================================================== */
/* Win32 scalar types.  The guest is 32-bit x86, so every pointer-sized    */
/* type is 32 bits wide no matter what the host is.                       */
/* ====================================================================== */
typedef int32_t BOOL;
typedef int32_t LONG;
typedef uint32_t ULONG;
typedef uint32_t DWORD;
typedef uint32_t DWORD32;
typedef int16_t SHORT;
typedef uint16_t WORD;
typedef uint8_t BYTE;
typedef uint8_t UCHAR;
typedef int8_t CHAR;
typedef uint16_t WCHAR;
typedef uint32_t UINT;
typedef int32_t INT;
typedef uint32_t UINT32;
typedef int32_t INT32;
typedef uint64_t UINT64;
typedef int64_t INT64;
typedef uint64_t DWORDLONG;
typedef int64_t LONGLONG;
typedef uint32_t SIZE_T;    /* 32-bit guest */
typedef int32_t SSIZE_T;
typedef uint32_t ULONG_PTR;
typedef int32_t LONG_PTR;
typedef uint32_t DWORD_PTR;
typedef uint32_t UINT_PTR;  /* also WPARAM/LPARAM/LOGPALETTE index */
typedef uint32_t WPARAM;
typedef int32_t LPARAM;
typedef int32_t LRESULT;
typedef uint32_t COLORREF;
typedef uint32_t LCID;
typedef uint32_t LCTYPE;
typedef uint32_t REGSAM;
typedef uint32_t ACCESS_MASK;
typedef uint32_t ATOM;
typedef int32_t HRESULT;

/* Guest pointers are 32-bit addresses into cpu->mem, on every host.  Keeping
 * them as uint32_t is what makes the structures below match the 32-bit MSVC
 * layout the guest expects. */
typedef uint32_t LPVOID;
typedef uint32_t LPCVOID;
typedef uint32_t LPSTR;
typedef uint32_t LPCSTR;
typedef uint32_t LPWSTR;
typedef uint32_t LPCWSTR;
typedef uint32_t LPBYTE;
typedef uint32_t LPDWORD;
typedef uint32_t LPBOOL;
typedef uint32_t LPWORD;
typedef uint32_t PVOID;
typedef uint32_t PBOOL;

/* Handles: opaque 32-bit values. */
typedef uint32_t HANDLE;
typedef uint32_t HMODULE;
typedef uint32_t HINSTANCE;
typedef uint32_t HWND;
typedef uint32_t HDC;
typedef uint32_t HMENU;
typedef uint32_t HICON;
typedef uint32_t HCURSOR;
typedef uint32_t HBRUSH;
typedef uint32_t HFONT;
typedef uint32_t HKEY;
typedef uint32_t HRSRC;
typedef uint32_t HGLOBAL;
typedef uint32_t HLOCAL;
typedef uint32_t HTASK;
typedef uint32_t HMAPPING;
typedef uint32_t HFILE;

typedef uint32_t PHANDLE;
typedef uint32_t LPHANDLE;
typedef uint32_t PHKEY;
typedef uint32_t LPHWND;
typedef uint32_t FARPROC;

/* ====================================================================== */
/* Constants                                                              */
/* ====================================================================== */
#define MAX_PATH 260
#define TRUE 1
#define FALSE 0
#define NULL_HANDLE ((HANDLE)0)
#define INVALID_HANDLE_VALUE ((HANDLE)0xFFFFFFFFu)
#define INVALID_SET_FILE_POINTER ((DWORD)0xFFFFFFFFu)
#define MAXDWORD 0xFFFFFFFFu

/* GetLastError */
#define NO_ERROR 0
#define ERROR_SUCCESS 0
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_TOO_MANY_OPEN_FILES 4
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_INVALID_PARAMETER 87
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_INVALID_NAME 123
#define ERROR_ALREADY_EXISTS 183
#define ERROR_ENVVAR_NOT_FOUND 203
#define ERROR_FILENAME_EXCED_RANGE 206
#define ERROR_MORE_DATA 234
#define ERROR_NO_MORE_FILES 18
#define ERROR_OPERATION_ABORTED 995
#define ERROR_IO_PENDING 997
#define ERROR_IO_INCOMPLETE 996
#define ERROR_HANDLE_EOF 38
#define ERROR_IO_DEVICE 1117
#define ERROR_NOT_SUPPORTED 50
#define ERROR_CALL_NOT_IMPLEMENTED 120
#define ERROR_MOD_NOT_FOUND 126
#define ERROR_PROC_NOT_FOUND 127
#define ERROR_INVALID_DATA 13

/* CreateFile */
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define GENERIC_EXECUTE 0x20000000u
#define GENERIC_ALL 0x10000000u
#define FILE_SHARE_READ 0x00000001u
#define FILE_SHARE_WRITE 0x00000002u
#define FILE_SHARE_DELETE 0x00000004u
#define OPEN_EXISTING 3
#define CREATE_NEW 1
#define CREATE_ALWAYS 2
#define OPEN_ALWAYS 4
#define TRUNCATE_EXISTING 5
#define FILE_ATTRIBUTE_READONLY 0x01
#define FILE_ATTRIBUTE_HIDDEN 0x02
#define FILE_ATTRIBUTE_SYSTEM 0x04
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_ATTRIBUTE_ARCHIVE 0x20
#define FILE_ATTRIBUTE_NORMAL 0x80
#define FILE_ATTRIBUTE_TEMPORARY 0x100
#define FILE_FLAG_WRITE_THROUGH 0x80000000u
#define FILE_FLAG_OVERLAPPED 0x40000000u
#define FILE_FLAG_NO_BUFFERING 0x20000000u
#define FILE_FLAG_RANDOM_ACCESS 0x10000000u
#define FILE_FLAG_DELETE_ON_CLOSE 0x04000000u
#define FILE_FLAG_SEQUENTIAL_SCAN 0x08000000u
#define FILE_BEGIN 0
#define FILE_CURRENT 1
#define FILE_END 2
#define FILE_TYPE_UNKNOWN 0
#define FILE_TYPE_DISK 1
#define FILE_TYPE_CHAR 2
#define FILE_TYPE_PIPE 3
#define FILE_TYPE_REMOTE 0x8000
#define INVALID_FILE_SIZE 0xFFFFFFFFu
#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
#define INVALID_SET_FILE_POINTER_VALUE 0xFFFFFFFFu
#define MOVEFILE_REPLACE_EXISTING 1
#define MOVEFILE_COPY_ALLOWED 2
#define STD_INPUT_HANDLE ((DWORD)-10)
#define STD_OUTPUT_HANDLE ((DWORD)-11)
#define STD_ERROR_HANDLE ((DWORD)-12)
#define DRIVE_UNKNOWN 0
#define DRIVE_NO_ROOT_DIR 1
#define DRIVE_REMOVABLE 2
#define DRIVE_FIXED 3
#define DRIVE_REMOTE 4
#define DRIVE_CDROM 5
#define DRIVE_RAMDISK 6

/* FindFirstFile */
#define FILE_ATTRIBUTE_DEVICE 0x40
#define FILE_ATTRIBUTE_REPARSE_POINT 0x400

/* Virtual memory */
#define MEM_COMMIT 0x00001000u
#define MEM_RESERVE 0x00002000u
#define MEM_DECOMMIT 0x00004000u
#define MEM_RELEASE 0x00008000u
#define MEM_FREE 0x00010000u
#define MEM_PRIVATE 0x00020000u
#define MEM_MAPPED 0x00040000u
#define MEM_RESET 0x00080000u
#define MEM_TOP_DOWN 0x00100000u
#define PAGE_NOACCESS 0x01u
#define PAGE_READONLY 0x02u
#define PAGE_READWRITE 0x04u
#define PAGE_WRITECOPY 0x08u
#define PAGE_EXECUTE 0x10u
#define PAGE_EXECUTE_READ 0x20u
#define PAGE_EXECUTE_READWRITE 0x40u
#define PAGE_EXECUTE_WRITECOPY 0x80u
#define PAGE_GUARD 0x100u
#define PAGE_NOCACHE 0x200u

/* Heap */
#define HEAP_NO_SERIALIZE 0x00000001u
#define HEAP_GENERATE_EXCEPTIONS 0x00000004u
#define HEAP_ZERO_MEMORY 0x00000008u
#define HEAP_REALLOC_IN_PLACE_ONLY 0x00000010u

/* Wait */
#define WAIT_OBJECT_0 0x00000000u
#define WAIT_ABANDONED 0x00000080u
#define WAIT_TIMEOUT 0x00000102u
#define WAIT_FAILED 0xFFFFFFFFu
#define INFINITE 0xFFFFFFFFu
#define MAXIMUM_WAIT_OBJECTS 64

/* Threads */
#define THREAD_PRIORITY_IDLE (-15)
#define THREAD_PRIORITY_LOWEST (-2)
#define THREAD_PRIORITY_BELOW_NORMAL (-1)
#define THREAD_PRIORITY_NORMAL 0
#define THREAD_PRIORITY_ABOVE_NORMAL 1
#define THREAD_PRIORITY_HIGHEST 2
#define THREAD_PRIORITY_TIME_CRITICAL 15
#define CREATE_SUSPENDED 0x00000004u
#define STILL_ACTIVE 259
#define STACK_SIZE_PARAM_IS_A_RESERVATION 0x00010000u

/* Events / mutexes */
#define EVENT_MODIFY_STATE 0x0002u
#define MUTEX_ALL_ACCESS 0x001F0001u
#define SYNCHRONIZE 0x00100000u

/* Exception codes */
#define EXCEPTION_ACCESS_VIOLATION 0xC0000005u
#define EXCEPTION_NONCONTINUABLE 0x1u
#define EXCEPTION_UNWINDING 0x2u

/* Process arch / version */
#define PROCESSOR_ARCHITECTURE_INTEL 0
#define PROCESSOR_ARCHITECTURE_ARM 5
#define PROCESSOR_ARCHITECTURE_AMD64 9
#define PROCESSOR_INTEL_PENTIUM 586
#define VER_PLATFORM_WIN32S 0
#define VER_PLATFORM_WIN32_WINDOWS 1
#define VER_PLATFORM_WIN32_NT 2
#define VER_PLATFORM_WIN32_CE 3
#define WINVER 0x0500
#define _WIN32_WINNT 0x0500

/* Code pages */
#define CP_ACP 0
#define CP_OEMCP 1
#define CP_MACCP 2
#define CP_THREAD_ACP 3
#define CP_SYMBOL 42
#define CP_UTF7 65000
#define CP_UTF8 65001
#define WC_COMPOSITECHECK 0x200
#define WC_DISCARDNS 0x010
#define WC_SEPCHARS 0x020
#define WC_DEFAULTCHAR 0x040
#define MB_PRECOMPOSED 0x01
#define MB_COMPOSITE 0x02
#define MB_USEGLYPHCHARS 0x04
#define MB_ERR_INVALID_CHARS 0x08
#define IS_TEXT_UNICODE_ASCII16 0x0001
#define IS_TEXT_UNICODE_STATISTICS 0x0002
#define IS_TEXT_UNICODE_CONTROLS 0x0004
#define IS_TEXT_UNICODE_SIGNATURE 0x0008
#define IS_TEXT_UNICODE_UNICODE_MASK 0x000F
#define LCMAP_LOWERCASE 0x00000100
#define LCMAP_UPPERCASE 0x00000200
#define LCMAP_SORTKEY 0x00000400
#define LCMAP_BYTEREV 0x00000800
#define LCMAP_LINGUISTIC_CASING 0x01000000
#define SORT_STRINGSORT 0x00001000
#define SORT_DEFAULT 0x00000000
#define NORM_IGNORECASE 0x00000001
#define NORM_IGNORENONSPACE 0x00000002
#define NORM_IGNORESYMBOLS 0x00000004
#define NORM_IGNOREKANATYPE 0x00010000
#define NORM_IGNOREWIDTH 0x00020000
#define CSTR_LESS_THAN 1
#define CSTR_EQUAL 2
#define CSTR_GREATER_THAN 3
#define LOCALE_SYSTEM_DEFAULT ((LCID)0x0800)
#define LOCALE_USER_DEFAULT ((LCID)0x0400)
#define LOCALE_NEUTRAL ((LCID)0x0000)
#define LOCALE_SABBREVCTRYNAME 0x00000007
#define LOCALE_SENGLANGUAGE 0x00001001
#define LOCALE_SENGCOUNTRY 0x00001002
#define LOCALE_IDEFAULTLANGUAGE 0x00001005
#define LOCALE_IDEFAULTCOUNTRY 0x00001006
#define LOCALE_IDEFAULTCODEPAGE 0x00001007
#define LOCALE_IDEFAULTANSICODEPAGE 0x00001004
#define LOCALE_SDECIMAL 0x0000000E
#define LOCALE_STHOUSAND 0x0000000F
#define LOCALE_ILANGUAGE 0x00000001
#define LOCALE_RETURN_NUMBER 0x20000000

/* Registry */
#define HKEY_CLASSES_ROOT ((HKEY)0x80000000u)
#define HKEY_CURRENT_USER ((HKEY)0x80000001u)
#define HKEY_LOCAL_MACHINE ((HKEY)0x80000002u)
#define HKEY_USERS ((HKEY)0x80000003u)
#define HKEY_CURRENT_CONFIG ((HKEY)0x80000005u)
#define KEY_QUERY_VALUE 0x0001u
#define KEY_SET_VALUE 0x0002u
#define KEY_CREATE_SUB_KEY 0x0004u
#define KEY_ENUMERATE_SUB_KEYS 0x0008u
#define KEY_NOTIFY 0x0010u
#define KEY_CREATE_LINK 0x0020u
#define KEY_READ 0x20019u
#define KEY_WRITE 0x20006u
#define KEY_ALL_ACCESS 0xF003Fu
#define REG_OPTION_NON_VOLATILE 0
#define REG_OPTION_VOLATILE 1
#define REG_NONE 0
#define REG_SZ 1
#define REG_EXPAND_SZ 2
#define REG_BINARY 3
#define REG_DWORD 4
#define REG_DWORD_LITTLE_ENDIAN 4
#define REG_DWORD_BIG_ENDIAN 5
#define REG_LINK 6
#define REG_MULTI_SZ 7
#define REG_RESOURCE_LIST 8
#define REG_FULL_RESOURCE_DESCRIPTOR 9
#define REG_RESOURCE_REQUIREMENTS_LIST 10
#define REG_CREATED_NEW_KEY 1
#define REG_OPENED_EXISTING_KEY 2

/* user32: window styles */
#define WS_OVERLAPPED 0x00000000u
#define WS_POPUP 0x80000000u
#define WS_CHILD 0x40000000u
#define WS_MINIMIZE 0x20000000u
#define WS_VISIBLE 0x10000000u
#define WS_DISABLED 0x08000000u
#define WS_CLIPSIBLINGS 0x04000000u
#define WS_CLIPCHILDREN 0x02000000u
#define WS_MAXIMIZE 0x01000000u
#define WS_CAPTION 0x00C00000u
#define WS_BORDER 0x00800000u
#define WS_DLGFRAME 0x00400000u
#define WS_VSCROLL 0x00200000u
#define WS_HSCROLL 0x00100000u
#define WS_SYSMENU 0x00080000u
#define WS_THICKFRAME 0x00040000u
#define WS_GROUP 0x00020000u
#define WS_TABSTOP 0x00010000u
#define WS_MINIMIZEBOX 0x00020000u
#define WS_MAXIMIZEBOX 0x00010000u
#define WS_OVERLAPPEDWINDOW 0x00CF0000u
#define WS_POPUPWINDOW 0x80880000u
#define WS_CAPTION_ONLY 0x00C00000u
#define WS_EX_DLGMODALFRAME 0x00000001u
#define WS_EX_TOPMOST 0x00000008u
#define WS_EX_ACCEPTFILES 0x00000010u
#define WS_EX_TOOLWINDOW 0x00000080u
#define WS_EX_APPWINDOW 0x00040000u

/* ShowWindow */
#define SW_HIDE 0
#define SW_SHOWNORMAL 1
#define SW_NORMAL 1
#define SW_SHOWMINIMIZED 2
#define SW_SHOWMAXIMIZED 3
#define SW_MAXIMIZE 3
#define SW_SHOWNOACTIVATE 4
#define SW_SHOW 5
#define SW_MINIMIZE 6
#define SW_SHOWMINNOACTIVE 7
#define SW_SHOWNA 8
#define SW_RESTORE 9
#define SW_SHOWDEFAULT 10
#define SW_MAX 10

#define GWL_WNDPROC (-4)
#define GWL_HINSTANCE (-6)
#define GWL_HWNDPARENT (-8)
#define GWL_STYLE (-16)
#define GWL_EXSTYLE (-20)
#define GWL_USERDATA (-21)
#define GWL_ID (-12)
#define GWLP_WNDPROC (-4)
#define GWLP_HINSTANCE (-6)
#define GWLP_HWNDPARENT (-8)
#define GWLP_USERDATA (-21)
#define GWLP_ID (-12)
#define GCL_MENUNAME (-8)
#define GCL_HBRBACKGROUND (-10)
#define GCL_HCURSOR (-12)
#define GCL_HICON (-14)
#define GCL_HMODULE (-16)
#define GCL_WNDPROC (-24)
#define GCL_STYLE (-26)
#define GCL_CBWNDEXTRA (-18)
#define GCL_CBCLSEXTRA (-20)

#define SM_CXSCREEN 0
#define SM_CYSCREEN 1
#define SM_CXVSCROLL 2
#define SM_CYHSCROLL 3
#define SM_CYCAPTION 4
#define SM_CXBORDER 5
#define SM_CYBORDER 6
#define SM_CXDLGFRAME 7
#define SM_CYDLGFRAME 8
#define SM_CYVTHUMB 9
#define SM_CXHTHUMB 10
#define SM_CXICON 11
#define SM_CYICON 12
#define SM_CXCURSOR 13
#define SM_CYCURSOR 14
#define SM_CYMENU 15
#define SM_CXFULLSCREEN 16
#define SM_CYFULLSCREEN 17
#define SM_CYKANJIWINDOW 18
#define SM_MOUSEPRESENT 19
#define SM_CXFRAME 32
#define SM_CYFRAME 33
#define SM_CXMIN 28
#define SM_CYMIN 29
#define SM_CXMAXIMIZED 61
#define SM_CYMAXIMIZED 62
#define SM_CXMINTRACK 34
#define SM_CYMINTRACK 35
#define SM_CMONITORS 80
#define SM_SAMEDISPLAYFORMAT 81
#define SM_CXSMICON 49
#define SM_CYSMICON 50
#define SM_CXSIZE 30
#define SM_CYSIZE 31

#define GW_HWNDFIRST 0
#define GW_HWNDLAST 1
#define GW_HWNDNEXT 2
#define GW_HWNDPREV 3
#define GW_OWNER 4
#define GW_CHILD 5
#define GW_MAX 5

#define MB_OK 0x00000000u
#define MB_OKCANCEL 0x00000001u
#define MB_ABORTRETRYIGNORE 0x00000002u
#define MB_YESNOCANCEL 0x00000003u
#define MB_YESNO 0x00000004u
#define MB_RETRYCANCEL 0x00000005u
#define MB_ICONHAND 0x00000010u
#define MB_ICONQUESTION 0x00000020u
#define MB_ICONEXCLAMATION 0x00000030u
#define MB_ICONASTERISK 0x00000040u
#define MB_DEFBUTTON1 0x00000000u
#define MB_DEFBUTTON2 0x00000100u
#define MB_TOPMOST 0x00040000u
#define IDOK 1
#define IDCANCEL 2
#define IDABORT 3
#define IDRETRY 4
#define IDIGNORE 5
#define IDYES 6
#define IDNO 7

#define WM_NULL 0x0000
#define WM_CREATE 0x0001
#define WM_DESTROY 0x0002
#define WM_MOVE 0x0003
#define WM_SIZE 0x0005
#define WM_ACTIVATE 0x0006
#define WM_SETFOCUS 0x0007
#define WM_KILLFOCUS 0x0008
#define WM_ENABLE 0x000A
#define WM_SETREDRAW 0x000B
#define WM_SETTEXT 0x000C
#define WM_GETTEXT 0x000D
#define WM_GETTEXTLENGTH 0x000E
#define WM_PAINT 0x000F
#define WM_CLOSE 0x0010
#define WM_QUERYENDSESSION 0x0011
#define WM_QUIT 0x0012
#define WM_QUERYOPEN 0x0013
#define WM_ERASEBKGND 0x0014
#define WM_SYSCOLORCHANGE 0x0015
#define WM_ENDSESSION 0x0016
#define WM_SHOWWINDOW 0x0018
#define WM_SETTINGCHANGE 0x001A
#define WM_DEVMODECHANGE 0x001B
#define WM_ACTIVATEAPP 0x001C
#define WM_FONTCHANGE 0x001D
#define WM_TIMECHANGE 0x001E
#define WM_CANCELMODE 0x001F
#define WM_SETCURSOR 0x0020
#define WM_MOUSEACTIVATE 0x0021
#define WM_CHILDACTIVATE 0x0022
#define WM_GETMINMAXINFO 0x0024
#define WM_PAINTICON 0x0026
#define WM_DRAWITEM 0x002B
#define WM_MEASUREITEM 0x002C
#define WM_DELETEITEM 0x002D
#define WM_VKEYTOITEM 0x002E
#define WM_CHARTOITEM 0x002F
#define WM_SETFONT 0x0030
#define WM_GETFONT 0x0031
#define WM_COMMAND 0x0111
#define WM_SYSCOMMAND 0x0112
#define WM_TIMER 0x0113
#define WM_HSCROLL 0x0114
#define WM_VSCROLL 0x0115
#define WM_INITMENU 0x0116
#define WM_INITMENUPOPUP 0x0117
#define WM_MENUSELECT 0x011F
#define WM_ENTERIDLE 0x0121
#define WM_MOUSEWHEEL 0x020A
#define WM_CTLCOLORMSGBOX 0x0132
#define WM_CTLCOLOREDIT 0x0133
#define WM_CTLCOLORLISTBOX 0x0134
#define WM_CTLCOLORBTN 0x0135
#define WM_CTLCOLORDLG 0x0136
#define WM_CTLCOLORSCROLLBAR 0x0137
#define WM_CTLCOLORSTATIC 0x0138
#define WM_CUT 0x0300
#define WM_COPY 0x0301
#define WM_PASTE 0x0302
#define WM_CLEAR 0x0303
#define WM_UNDO 0x0304
#define WM_KEYDOWN 0x0100
#define WM_KEYUP 0x0101
#define WM_CHAR 0x0102
#define WM_DEADCHAR 0x0103
#define WM_SYSKEYDOWN 0x0104
#define WM_SYSKEYUP 0x0105
#define WM_SYSCHAR 0x0106
#define WM_MOUSEMOVE 0x0200
#define WM_LBUTTONDOWN 0x0201
#define WM_LBUTTONUP 0x0202
#define WM_LBUTTONDBLCLK 0x0203
#define WM_RBUTTONDOWN 0x0204
#define WM_RBUTTONUP 0x0205
#define WM_RBUTTONDBLCLK 0x0206
#define WM_MBUTTONDOWN 0x0207
#define WM_MBUTTONUP 0x0208
#define WM_MBUTTONDBLCLK 0x0209
#define WM_USER 0x0400
#define WM_APP 0x8000
#define PM_NOREMOVE 0x0000
#define PM_REMOVE 0x0001
#define PM_NOYIELD 0x0002
#define PM_QS_INPUT 0x00050000
#define PM_QS_PAINT 0x00100000
#define PM_QS_POSTMESSAGE 0x00080000

#define WHITE_BRUSH 0
#define LTGRAY_BRUSH 1
#define GRAY_BRUSH 2
#define DKGRAY_BRUSH 3
#define BLACK_BRUSH 4
#define NULL_BRUSH 5
#define IDC_ARROW 32512
#define IDI_APPLICATION 32512
#define IDC_WAIT 32513
#define IDC_CROSS 32515
#define IDI_QUESTION 32514
#define MF_BYCOMMAND 0

#define VK_LBUTTON 0x01
#define VK_RBUTTON 0x02
#define VK_CANCEL 0x03
#define VK_MBUTTON 0x04
#define VK_BACK 0x08
#define VK_TAB 0x09
#define VK_CLEAR 0x0C
#define VK_RETURN 0x0D
#define VK_SHIFT 0x10
#define VK_CONTROL 0x11
#define VK_MENU 0x12
#define VK_PAUSE 0x13
#define VK_CAPITAL 0x14
#define VK_ESCAPE 0x1B
#define VK_SPACE 0x20
#define VK_PRIOR 0x21
#define VK_NEXT 0x22
#define VK_END 0x23
#define VK_HOME 0x24
#define VK_LEFT 0x25
#define VK_UP 0x26
#define VK_RIGHT 0x27
#define VK_DOWN 0x28
#define VK_SNAPSHOT 0x2C
#define VK_INSERT 0x2D
#define VK_DELETE 0x2E
#define VK_NUMPAD0 0x60
#define VK_F1 0x70
#define VK_F2 0x71
#define VK_F3 0x72
#define VK_F4 0x73
#define VK_F5 0x74
#define VK_F6 0x75
#define VK_F7 0x76
#define VK_F8 0x77
#define VK_F9 0x78
#define VK_F10 0x79
#define VK_F11 0x7A
#define VK_F12 0x7B
#define VK_NUMLOCK 0x90
#define VK_SCROLL 0x91
#define VK_LSHIFT 0xA0
#define VK_RSHIFT 0xA1
#define VK_LCONTROL 0xA2
#define VK_RCONTROL 0xA3
#define VK_LMENU 0xA4
#define VK_RMENU 0xA5
#define MK_LBUTTON 0x0001
#define MK_RBUTTON 0x0002
#define MK_SHIFT 0x0004
#define MK_CONTROL 0x0008
#define MK_MBUTTON 0x0010

#define DISP_CHANGE_SUCCESSFUL 0
#define DISP_CHANGE_BADMODE (-2)
#define ENUM_CURRENT_SETTINGS ((DWORD)-1)
#define DM_BITSPERPEL 0x00040000u
#define DM_PELSWIDTH 0x00080000u
#define DM_PELSHEIGHT 0x00100000u
#define DM_DISPLAYFREQUENCY 0x00400000u
#define CCHDEVICENAME 32
#define CCHFORMNAME 32
#define DM_SPECVERSION 0x0401
#define COLORONCOLOR 3
#define HALFTONE 4
#define DIB_RGB_COLORS 0
#define BI_RGB 0

/* ====================================================================== */
/* Guest-visible structures.  Layouts match 32-bit MSVC exactly; they are  */
/* written directly into guest memory, so the sizes are asserted below.    */
/* ====================================================================== */
typedef struct _FILETIME {
  DWORD dwLowDateTime;
  DWORD dwHighDateTime;
} FILETIME, *LPFILETIME;

typedef struct _SYSTEMTIME {
  WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds;
} SYSTEMTIME, *LPSYSTEMTIME;

typedef struct _WIN32_FIND_DATAA {
  DWORD dwFileAttributes;
  FILETIME ftCreationTime;
  FILETIME ftLastAccessTime;
  FILETIME ftLastWriteTime;
  DWORD nFileSizeHigh;
  DWORD nFileSizeLow;
  DWORD dwReserved0;
  DWORD dwReserved1;
  CHAR cFileName[MAX_PATH];
  CHAR cAlternateFileName[14];
} WIN32_FIND_DATAA, *LPWIN32_FIND_DATAA;

typedef struct _WIN32_FIND_DATAW {
  DWORD dwFileAttributes;
  FILETIME ftCreationTime;
  FILETIME ftLastAccessTime;
  FILETIME ftLastWriteTime;
  DWORD nFileSizeHigh;
  DWORD nFileSizeLow;
  DWORD dwReserved0;
  DWORD dwReserved1;
  WCHAR cFileName[MAX_PATH];
  WCHAR cAlternateFileName[14];
} WIN32_FIND_DATAW, *LPWIN32_FIND_DATAW;

typedef struct _SECURITY_ATTRIBUTES {
  DWORD nLength;
  LPVOID lpSecurityDescriptor;
  BOOL bInheritHandle;
} SECURITY_ATTRIBUTES, *LPSECURITY_ATTRIBUTES;

typedef struct _OVERLAPPED {
  ULONG_PTR Internal;
  ULONG_PTR InternalHigh;
  union {
    struct { DWORD Offset; DWORD OffsetHigh; } s;
    PVOID Pointer;
  } u;
  HANDLE hEvent;
} OVERLAPPED, *LPOVERLAPPED;

typedef struct _SYSTEM_INFO {
  union {
    DWORD dwOemId;
    struct { WORD wProcessorArchitecture; WORD wReserved; } s;
  } u;
  DWORD dwPageSize;
  LPVOID lpMinimumApplicationAddress;
  LPVOID lpMaximumApplicationAddress;
  DWORD_PTR dwActiveProcessorMask;
  DWORD dwNumberOfProcessors;
  DWORD dwProcessorType;
  DWORD dwAllocationGranularity;
  WORD wProcessorLevel;
  WORD wProcessorRevision;
} SYSTEM_INFO, *LPSYSTEM_INFO;

typedef struct _OSVERSIONINFOA {
  DWORD dwOSVersionInfoSize;
  DWORD dwMajorVersion;
  DWORD dwMinorVersion;
  DWORD dwBuildNumber;
  DWORD dwPlatformId;
  CHAR szCSDVersion[128];
} OSVERSIONINFOA, *LPOSVERSIONINFOA;
typedef OSVERSIONINFOA OSVERSIONINFO;

typedef struct _MEMORYSTATUS {
  DWORD dwLength;
  DWORD dwMemoryLoad;
  SIZE_T dwTotalPhys;
  SIZE_T dwAvailPhys;
  SIZE_T dwTotalPageFile;
  SIZE_T dwAvailPageFile;
  SIZE_T dwTotalVirtual;
  SIZE_T dwAvailVirtual;
} MEMORYSTATUS, *LPMEMORYSTATUS;

typedef struct _MEMORY_BASIC_INFORMATION {
  PVOID BaseAddress;
  PVOID AllocationBase;
  DWORD AllocationProtect;
  SIZE_T RegionSize;
  DWORD State;
  DWORD Protect;
  DWORD Type;
} MEMORY_BASIC_INFORMATION, *PMEMORY_BASIC_INFORMATION;

typedef struct _STARTUPINFOA {
  DWORD cb;
  LPSTR lpReserved;
  LPSTR lpDesktop;
  LPSTR lpTitle;
  DWORD dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars;
  DWORD dwFillAttribute;
  DWORD dwFlags;
  WORD wShowWindow;
  WORD cbReserved2;
  LPBYTE lpReserved2;
  HANDLE hStdInput;
  HANDLE hStdOutput;
  HANDLE hStdError;
} STARTUPINFOA, *LPSTARTUPINFOA;

typedef struct _PROCESS_INFORMATION {
  HANDLE hProcess;
  HANDLE hThread;
  DWORD dwProcessId;
  DWORD dwThreadId;
} PROCESS_INFORMATION, *LPPROCESS_INFORMATION;

typedef struct _CPINFO {
  UINT MaxCharSize;
  BYTE DefaultChar[2];
  BYTE LeadByte[12];
} CPINFO, *LPCPINFO;

typedef struct _TIME_ZONE_INFORMATION {
  LONG Bias;
  WCHAR StandardName[32];
  SYSTEMTIME StandardDate;
  LONG StandardBias;
  WCHAR DaylightName[32];
  SYSTEMTIME DaylightDate;
  LONG DaylightBias;
} TIME_ZONE_INFORMATION, *LPTIME_ZONE_INFORMATION;

typedef struct _FILETIME_SET {
  FILETIME ftCreationTime;
  FILETIME ftLastAccessTime;
  FILETIME ftLastWriteTime;
} FILETIME_SET;

/* ---- user32 ---- */
typedef struct tagPOINT { LONG x, y; } POINT, *LPPOINT;
typedef struct tagSIZE { LONG cx, cy; } SIZE, *LPSIZE;
typedef struct tagRECT { LONG left, top, right, bottom; } RECT, *LPRECT;
typedef const RECT *LPCRECT;
typedef struct tagMSG {
  HWND hwnd;
  UINT message;
  WPARAM wParam;
  LPARAM lParam;
  DWORD time;
  POINT pt;
} MSG, *LPMSG;

typedef uint32_t WNDPROC;   /* guest code address */

typedef struct tagWNDCLASSA {
  UINT style;
  WNDPROC lpfnWndProc;
  int cbClsExtra;
  int cbWndExtra;
  HINSTANCE hInstance;
  HICON hIcon;
  HCURSOR hCursor;
  HBRUSH hbrBackground;
  LPCSTR lpszMenuName;
  LPCSTR lpszClassName;
} WNDCLASSA, *LPWNDCLASSA;

typedef struct tagWNDCLASSW {
  UINT style;
  WNDPROC lpfnWndProc;
  int cbClsExtra;
  int cbWndExtra;
  HINSTANCE hInstance;
  HICON hIcon;
  HCURSOR hCursor;
  HBRUSH hbrBackground;
  LPCWSTR lpszMenuName;
  LPCWSTR lpszClassName;
} WNDCLASSW, *LPWNDCLASSW;

typedef struct tagCREATESTRUCTA {
  LPVOID lpCreateParams;
  HINSTANCE hInstance;
  HMENU hMenu;
  HWND hwndParent;
  int cy;
  int cx;
  int y;
  int x;
  LONG style;
  LPCSTR lpszName;
  LPCSTR lpszClass;
  DWORD dwExStyle;
} CREATESTRUCTA, *LPCREATESTRUCTA;

typedef struct tagPAINTSTRUCT {
  HDC hdc;
  BOOL fErase;
  RECT rcPaint;
  BOOL fRestore;
  BOOL fIncUpdate;
  BYTE rgbReserved[32];
} PAINTSTRUCT, *LPPAINTSTRUCT;

/* DEVMODEA, laid out for Windows 2000+ (guest reads dmPelsWidth at 108). */
typedef struct _DEVMODEA {
  CHAR dmDeviceName[CCHDEVICENAME];
  WORD dmSpecVersion;
  WORD dmDriverVersion;
  WORD dmSize;
  WORD dmDriverExtra;
  DWORD dmFields;
  union {
    struct {
      SHORT dmOrientation, dmPaperSize, dmPaperLength, dmPaperWidth;
      SHORT dmScale, dmCopies, dmDefaultSource, dmPrintQuality;
    } p;
    struct { POINT dmPosition; DWORD dmDisplayOrientation;
             DWORD dmDisplayFixedOutput; } d;
  } u;
  SHORT dmColor, dmDuplex, dmYResolution, dmTTOption, dmCollate;
  CHAR dmFormName[CCHFORMNAME];
  WORD dmLogPixels;
  DWORD dmBitsPerPel;
  DWORD dmPelsWidth;
  DWORD dmPelsHeight;
  union { DWORD dmDisplayFlags; DWORD dmNup; } u2;
  DWORD dmDisplayFrequency;
  DWORD dmICMMethod;
  DWORD dmICMIntent;
  DWORD dmMediaType;
  DWORD dmDitherType;
  DWORD dmReserved1;
  DWORD dmReserved2;
  DWORD dmPanningWidth;
  DWORD dmPanningHeight;
} DEVMODEA, *LPDEVMODEA;

typedef struct _DISK_FREE_SPACE {
  DWORD SectorsPerCluster;
  DWORD BytesPerSector;
  DWORD NumberOfFreeClusters;
  DWORD TotalNumberOfClusters;
} DISK_FREE_SPACE;

/* Compile-time layout checks (32-bit MSVC sizes). */
#define WIN32_SIZE_ASSERT(tag, n) \
  typedef char win32_size_assert_##tag[(sizeof(tag) == (n)) ? 1 : -1]
WIN32_SIZE_ASSERT(FILETIME, 8);
WIN32_SIZE_ASSERT(SYSTEMTIME, 16);
WIN32_SIZE_ASSERT(WIN32_FIND_DATAA, 320);
WIN32_SIZE_ASSERT(WIN32_FIND_DATAW, 592);
WIN32_SIZE_ASSERT(SECURITY_ATTRIBUTES, 12);
WIN32_SIZE_ASSERT(OVERLAPPED, 20);
WIN32_SIZE_ASSERT(SYSTEM_INFO, 36);
WIN32_SIZE_ASSERT(OSVERSIONINFOA, 148);
WIN32_SIZE_ASSERT(MEMORYSTATUS, 32);
WIN32_SIZE_ASSERT(MEMORY_BASIC_INFORMATION, 28);
WIN32_SIZE_ASSERT(STARTUPINFOA, 68);
WIN32_SIZE_ASSERT(CPINFO, 20);
WIN32_SIZE_ASSERT(TIME_ZONE_INFORMATION, 172);
WIN32_SIZE_ASSERT(POINT, 8);
WIN32_SIZE_ASSERT(RECT, 16);
WIN32_SIZE_ASSERT(MSG, 28);
WIN32_SIZE_ASSERT(WNDCLASSA, 40);
WIN32_SIZE_ASSERT(CREATESTRUCTA, 48);
WIN32_SIZE_ASSERT(PAINTSTRUCT, 64);
WIN32_SIZE_ASSERT(DEVMODEA, 156);
#undef WIN32_SIZE_ASSERT

/* ====================================================================== */
/* Runtime entry points (implemented by the port)                         */
/* ====================================================================== */

/* Initialise the shim for a guest CPU.  heap_base/heap_size select the guest
 * memory window used by the Win32 heap; pass 0/0 to derive a default from
 * cpu->mem_size (see src/os_port.c: win32_default_heap).  Must be called once
 * before any stub runs. */
void win32_init(struct cpu *cpu, uint32_t heap_base, uint32_t heap_size);

/* Root directory of the *host* file system that backs the guest's virtual
 * "C:\" drive.  On Android this is the app's external files directory, e.g.
 *   win32_set_root("/storage/emulated/0/Android/data/org.enclave.port/files");
 * Pass "" to use the process working directory.  May be called before or
 * after win32_init(). */
void win32_set_root(const char *host_root);

/* Optional: pin the guest address range the shim may hand out (heap + VirtualAlloc). */
void win32_set_memory_window(struct cpu *cpu, uint32_t lo, uint32_t hi);

/* Write the shim's internal state (registry hive) back to disk. */
void win32_flush(void);

/* Free all shim state (unit tests). */
void win32_shutdown(void);

/* ---- hooks the port installs ------------------------------------------- */

/* Synchronously call a guest function from inside a stub (needed by
 * DispatchMessageA / CreateWindowExA so the guest window procedure runs with
 * the message arguments on its stack).  nargs values are 32-bit stack
 * arguments, argument 0 first.  Returns the guest's eax.  A port built on
 * srec.h implements this by pushing the arguments in reverse order, pushing a
 * sentinel return address outside [img_base, img_base+0x10000000), calling
 * srec_entry(), then restoring cpu->halt -- see README.md. */
typedef uint32_t (*win32_guest_call_fn)(struct cpu *cpu, uint32_t guest_fn,
                                        const uint32_t *args, unsigned nargs);
void win32_set_guest_call(win32_guest_call_fn fn);

/* Runs a Win32 thread body: a new thread created by CreateThread owns a CPU
 * record and must start executing guest code at `start` with `param` in
 * [esp+4].  Without this hook CreateThread creates a real thread that exits
 * immediately (useful for host tests). */
typedef void (*win32_thread_body_fn)(struct cpu *cpu, uint32_t start,
                                     uint32_t param);
void win32_set_thread_body(win32_thread_body_fn fn);

/* ---- display abstraction (implemented by the platform layer) ----------- */
typedef struct win32_window_info {
  int id;               /* shim-assigned window number */
  const char *title;
  const char *class_name;
  int x, y, width, height;
  uint32_t style, ex_style;
  int visible;
} win32_window_info;

typedef struct win32_display_ops {
  const char *name;
  int  (*window_create)(void *user, const win32_window_info *w);
  void (*window_destroy)(void *user, int id);
  void (*window_show)(void *user, int id, int cmd);
  void (*window_move)(void *user, int id, int x, int y, int w, int h);
  void (*window_title)(void *user, int id, const char *title);
  void (*window_present)(void *user, int id);
  int  (*message_box)(void *user, const char *text, const char *caption,
                      unsigned type);
  void (*beep)(void *user, unsigned type);
  void (*screen_size)(void *user, int *w, int *h);
  void (*pump)(void *user);   /* called while the guest message loop idles */
  void (*shutdown)(void *user);
} win32_display_ops;

void win32_set_display(const win32_display_ops *ops, void *user);

/* Inject an input/OS message from the platform layer (thread safe). */
void win32_post_input(uint32_t hwnd, unsigned msg, uint32_t wparam,
                      uint32_t lparam);
/* Update the key state polled by GetKeyState/GetAsyncKeyState. */
void win32_set_key_state(int vk, int down);
/* Ask GetMessageA to return WM_QUIT (e.g. Android activity destroyed). */
void win32_request_quit(int exit_code);

/* ====================================================================== */
/* Stub declarations: every symbol below is callable from generated code  */
/* as `win_<dll>_<name>` with the calling convention documented above.    */
/* ====================================================================== */
#define WIN32_STUB(fn) void fn(struct cpu *cpu)

/* ---- kernel32.dll ---- */
WIN32_STUB(win_kernel32_HeapCreate);
WIN32_STUB(win_kernel32_HeapDestroy);
WIN32_STUB(win_kernel32_HeapAlloc);
WIN32_STUB(win_kernel32_HeapReAlloc);
WIN32_STUB(win_kernel32_HeapFree);
WIN32_STUB(win_kernel32_HeapSize);
WIN32_STUB(win_kernel32_GetProcessHeap);
WIN32_STUB(win_kernel32_VirtualAlloc);
WIN32_STUB(win_kernel32_VirtualFree);
WIN32_STUB(win_kernel32_VirtualProtect);
WIN32_STUB(win_kernel32_VirtualQuery);
WIN32_STUB(win_kernel32_CreateFileA);
WIN32_STUB(win_kernel32_CreateFileW);
WIN32_STUB(win_kernel32_ReadFile);
WIN32_STUB(win_kernel32_WriteFile);
WIN32_STUB(win_kernel32_SetFilePointer);
WIN32_STUB(win_kernel32_SetEndOfFile);
WIN32_STUB(win_kernel32_GetFileSize);
WIN32_STUB(win_kernel32_GetFileType);
WIN32_STUB(win_kernel32_FlushFileBuffers);
WIN32_STUB(win_kernel32_CloseHandle);
WIN32_STUB(win_kernel32_DeleteFileA);
WIN32_STUB(win_kernel32_GetFileAttributesA);
WIN32_STUB(win_kernel32_GetFileTime);
WIN32_STUB(win_kernel32_SetFileTime);
WIN32_STUB(win_kernel32_GetOverlappedResult);
WIN32_STUB(win_kernel32_FindFirstFileA);
WIN32_STUB(win_kernel32_FindNextFileA);
WIN32_STUB(win_kernel32_FindClose);
WIN32_STUB(win_kernel32_CreateDirectoryA);
WIN32_STUB(win_kernel32_RemoveDirectoryA);
WIN32_STUB(win_kernel32_MoveFileA);
WIN32_STUB(win_kernel32_SetCurrentDirectoryA);
WIN32_STUB(win_kernel32_GetCurrentDirectoryA);
WIN32_STUB(win_kernel32_GetFullPathNameA);
WIN32_STUB(win_kernel32_GetModuleFileNameA);
WIN32_STUB(win_kernel32_GetModuleHandleA);
WIN32_STUB(win_kernel32_GetWindowsDirectoryA);
WIN32_STUB(win_kernel32_GetSystemDirectoryA);
WIN32_STUB(win_kernel32_GetDriveTypeA);
WIN32_STUB(win_kernel32_GetDiskFreeSpaceA);
WIN32_STUB(win_kernel32_CreateFileMappingA);
WIN32_STUB(win_kernel32_MapViewOfFile);
WIN32_STUB(win_kernel32_UnmapViewOfFile);
WIN32_STUB(win_kernel32_GetCurrentProcess);
WIN32_STUB(win_kernel32_GetCurrentProcessId);
WIN32_STUB(win_kernel32_GetCurrentThread);
WIN32_STUB(win_kernel32_GetCurrentThreadId);
WIN32_STUB(win_kernel32_GetTickCount);
WIN32_STUB(win_kernel32_Sleep);
WIN32_STUB(win_kernel32_CreateThread);
WIN32_STUB(win_kernel32_ExitThread);
WIN32_STUB(win_kernel32_TerminateThread);
WIN32_STUB(win_kernel32_ResumeThread);
WIN32_STUB(win_kernel32_GetExitCodeThread);
WIN32_STUB(win_kernel32_SetThreadPriority);
WIN32_STUB(win_kernel32_GetThreadTimes);
WIN32_STUB(win_kernel32_OpenProcess);
WIN32_STUB(win_kernel32_TerminateProcess);
WIN32_STUB(win_kernel32_ExitProcess);
WIN32_STUB(win_kernel32_WaitForSingleObject);
WIN32_STUB(win_kernel32_WaitForMultipleObjects);
WIN32_STUB(win_kernel32_InitializeCriticalSection);
WIN32_STUB(win_kernel32_EnterCriticalSection);
WIN32_STUB(win_kernel32_LeaveCriticalSection);
WIN32_STUB(win_kernel32_DeleteCriticalSection);
WIN32_STUB(win_kernel32_CreateEventA);
WIN32_STUB(win_kernel32_SetEvent);
WIN32_STUB(win_kernel32_ResetEvent);
WIN32_STUB(win_kernel32_PulseEvent);
WIN32_STUB(win_kernel32_CreateMutexA);
WIN32_STUB(win_kernel32_OpenMutexA);
WIN32_STUB(win_kernel32_ReleaseMutex);
WIN32_STUB(win_kernel32_InterlockedIncrement);
WIN32_STUB(win_kernel32_InterlockedDecrement);
WIN32_STUB(win_kernel32_TlsAlloc);
WIN32_STUB(win_kernel32_TlsFree);
WIN32_STUB(win_kernel32_TlsSetValue);
WIN32_STUB(win_kernel32_TlsGetValue);
WIN32_STUB(win_kernel32_GetLastError);
WIN32_STUB(win_kernel32_SetLastError);
WIN32_STUB(win_kernel32_GetVersion);
WIN32_STUB(win_kernel32_GetVersionExA);
WIN32_STUB(win_kernel32_QueryPerformanceCounter);
WIN32_STUB(win_kernel32_QueryPerformanceFrequency);
WIN32_STUB(win_kernel32_GetSystemInfo);
WIN32_STUB(win_kernel32_GetSystemMetrics);
WIN32_STUB(win_kernel32_GlobalMemoryStatus);
WIN32_STUB(win_kernel32_IsProcessorFeaturePresent);
WIN32_STUB(win_kernel32_GetSystemTime);
WIN32_STUB(win_kernel32_GetLocalTime);
WIN32_STUB(win_kernel32_GetSystemTimeAsFileTime);
WIN32_STUB(win_kernel32_FileTimeToSystemTime);
WIN32_STUB(win_kernel32_FileTimeToLocalFileTime);
WIN32_STUB(win_kernel32_GetTimeZoneInformation);
WIN32_STUB(win_kernel32_GetACP);
WIN32_STUB(win_kernel32_GetOEMCP);
WIN32_STUB(win_kernel32_IsValidCodePage);
WIN32_STUB(win_kernel32_GetCPInfo);
WIN32_STUB(win_kernel32_GetUserDefaultLCID);
WIN32_STUB(win_kernel32_IsValidLocale);
WIN32_STUB(win_kernel32_EnumSystemLocalesA);
WIN32_STUB(win_kernel32_GetLocaleInfoA);
WIN32_STUB(win_kernel32_GetLocaleInfoW);
WIN32_STUB(win_kernel32_LCMapStringA);
WIN32_STUB(win_kernel32_LCMapStringW);
WIN32_STUB(win_kernel32_CompareStringA);
WIN32_STUB(win_kernel32_CompareStringW);
WIN32_STUB(win_kernel32_GetStringTypeA);
WIN32_STUB(win_kernel32_GetStringTypeW);
WIN32_STUB(win_kernel32_MultiByteToWideChar);
WIN32_STUB(win_kernel32_WideCharToMultiByte);
WIN32_STUB(win_kernel32_lstrlenA);
WIN32_STUB(win_kernel32_lstrcpyA);
WIN32_STUB(win_kernel32_lstrcatA);
WIN32_STUB(win_kernel32_lstrcmpA);
WIN32_STUB(win_kernel32_lstrcmpiA);
WIN32_STUB(win_kernel32_lstrcpynA);
WIN32_STUB(win_kernel32_OutputDebugStringA);
WIN32_STUB(win_kernel32_FormatMessageA);
WIN32_STUB(win_kernel32_GetCommandLineA);
WIN32_STUB(win_kernel32_GetEnvironmentVariableA);
WIN32_STUB(win_kernel32_SetEnvironmentVariableA);
WIN32_STUB(win_kernel32_GetEnvironmentStrings);
WIN32_STUB(win_kernel32_GetEnvironmentStringsW);
WIN32_STUB(win_kernel32_FreeEnvironmentStringsA);
WIN32_STUB(win_kernel32_FreeEnvironmentStringsW);
WIN32_STUB(win_kernel32_GetStartupInfoA);
WIN32_STUB(win_kernel32_GetStdHandle);
WIN32_STUB(win_kernel32_SetStdHandle);
WIN32_STUB(win_kernel32_SetHandleCount);
WIN32_STUB(win_kernel32_LoadLibraryA);
WIN32_STUB(win_kernel32_FreeLibrary);
WIN32_STUB(win_kernel32_GetProcAddress);
WIN32_STUB(win_kernel32_IsBadReadPtr);
WIN32_STUB(win_kernel32_IsBadWritePtr);
WIN32_STUB(win_kernel32_IsBadCodePtr);
WIN32_STUB(win_kernel32_RaiseException);
WIN32_STUB(win_kernel32_RtlUnwind);
WIN32_STUB(win_kernel32_UnhandledExceptionFilter);
WIN32_STUB(win_kernel32_SetUnhandledExceptionFilter);
WIN32_STUB(win_kernel32_SetConsoleCtrlHandler);
WIN32_STUB(win_kernel32_SetErrorMode);
WIN32_STUB(win_kernel32_FatalAppExitA);
WIN32_STUB(win_kernel32_FindResourceA);
WIN32_STUB(win_kernel32_FindResourceW);
WIN32_STUB(win_kernel32_SizeofResource);
WIN32_STUB(win_kernel32_LoadResource);
WIN32_STUB(win_kernel32_LockResource);
WIN32_STUB(win_kernel32_LocalFree);

/* ---- advapi32.dll ---- */
WIN32_STUB(win_advapi32_RegOpenKeyExA);
WIN32_STUB(win_advapi32_RegOpenKeyA);
WIN32_STUB(win_advapi32_RegCreateKeyExA);
WIN32_STUB(win_advapi32_RegQueryValueExA);
WIN32_STUB(win_advapi32_RegSetValueExA);
WIN32_STUB(win_advapi32_RegCloseKey);
WIN32_STUB(win_advapi32_RegDeleteKeyA);
WIN32_STUB(win_advapi32_RegDeleteValueA);
WIN32_STUB(win_advapi32_RegEnumKeyExA);
WIN32_STUB(win_advapi32_RegEnumValueA);
WIN32_STUB(win_advapi32_RegFlushKey);

/* ---- user32.dll ---- */
WIN32_STUB(win_user32_RegisterClassA);
WIN32_STUB(win_user32_RegisterClassW);
WIN32_STUB(win_user32_UnregisterClassA);
WIN32_STUB(win_user32_CreateWindowExA);
WIN32_STUB(win_user32_CreateWindowExW);
WIN32_STUB(win_user32_DestroyWindow);
WIN32_STUB(win_user32_ShowWindow);
WIN32_STUB(win_user32_UpdateWindow);
WIN32_STUB(win_user32_GetMessageA);
WIN32_STUB(win_user32_GetMessageW);
WIN32_STUB(win_user32_PeekMessageA);
WIN32_STUB(win_user32_PeekMessageW);
WIN32_STUB(win_user32_TranslateMessage);
WIN32_STUB(win_user32_DispatchMessageA);
WIN32_STUB(win_user32_DispatchMessageW);
WIN32_STUB(win_user32_DefWindowProcA);
WIN32_STUB(win_user32_PostQuitMessage);
WIN32_STUB(win_user32_PostMessageA);
WIN32_STUB(win_user32_SendMessageA);
WIN32_STUB(win_user32_SetWindowLongA);
WIN32_STUB(win_user32_GetWindowLongA);
WIN32_STUB(win_user32_GetClassLongA);
WIN32_STUB(win_user32_SetWindowTextA);
WIN32_STUB(win_user32_GetWindowTextA);
WIN32_STUB(win_user32_GetClientRect);
WIN32_STUB(win_user32_GetWindowRect);
WIN32_STUB(win_user32_MoveWindow);
WIN32_STUB(win_user32_SetWindowPos);
WIN32_STUB(win_user32_SetFocus);
WIN32_STUB(win_user32_GetFocus);
WIN32_STUB(win_user32_SetCapture);
WIN32_STUB(win_user32_ReleaseCapture);
WIN32_STUB(win_user32_ClientToScreen);
WIN32_STUB(win_user32_ScreenToClient);
WIN32_STUB(win_user32_MessageBeep);
WIN32_STUB(win_user32_MessageBoxA);
WIN32_STUB(win_user32_AdjustWindowRect);
WIN32_STUB(win_user32_AdjustWindowRectEx);
WIN32_STUB(win_user32_GetDC);
WIN32_STUB(win_user32_ReleaseDC);
WIN32_STUB(win_user32_InvalidateRect);
WIN32_STUB(win_user32_ValidateRect);
WIN32_STUB(win_user32_BeginPaint);
WIN32_STUB(win_user32_EndPaint);
WIN32_STUB(win_user32_SetCursor);
WIN32_STUB(win_user32_GetCursor);
WIN32_STUB(win_user32_LoadCursorA);
WIN32_STUB(win_user32_LoadIconA);
WIN32_STUB(win_user32_SetTimer);
WIN32_STUB(win_user32_KillTimer);
WIN32_STUB(win_user32_GetKeyState);
WIN32_STUB(win_user32_GetKeyboardState);
WIN32_STUB(win_user32_MapVirtualKeyA);
WIN32_STUB(win_user32_GetAsyncKeyState);
WIN32_STUB(win_user32_GetSystemMetrics);
WIN32_STUB(win_user32_GetDesktopWindow);
WIN32_STUB(win_user32_GetParent);
WIN32_STUB(win_user32_GetWindow);
WIN32_STUB(win_user32_GetTopWindow);
WIN32_STUB(win_user32_GetActiveWindow);
WIN32_STUB(win_user32_SetActiveWindow);
WIN32_STUB(win_user32_IsWindow);
WIN32_STUB(win_user32_IsWindowVisible);
WIN32_STUB(win_user32_GetWindowThreadProcessId);
WIN32_STUB(win_user32_ShowCursor);
WIN32_STUB(win_user32_SetCursorPos);
WIN32_STUB(win_user32_GetCursorPos);
WIN32_STUB(win_user32_ChangeDisplaySettingsA);
WIN32_STUB(win_user32_EnumDisplaySettingsA);
WIN32_STUB(win_user32_GetDlgItem);
WIN32_STUB(win_user32_CreateDialogParamA);
WIN32_STUB(win_user32_EndDialog);
WIN32_STUB(win_user32_SetForegroundWindow);
WIN32_STUB(win_user32_GetForegroundWindow);
WIN32_STUB(win_user32_DrawTextA);
WIN32_STUB(win_user32_DrawTextW);
WIN32_STUB(win_user32_wsprintfA);

#undef WIN32_STUB

#ifdef __cplusplus
}
#endif
#endif /* WIN32_H */