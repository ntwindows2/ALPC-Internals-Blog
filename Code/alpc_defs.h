/*
 * alpc_defs.h
 *
 * Undocumented ALPC structures, constants, and NT function prototypes.
 * All ALPC APIs live in ntdll.dll and are resolved at runtime via GetProcAddress.
 *
 * Async design:
 *   Server  -> dedicated receive thread loops on NtAlpcSendWaitReceivePort (blocking)
 *   Client  -> dedicated send thread fires messages without waiting for a reply
 */

#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <winternl.h>   /* OBJECT_ATTRIBUTES, UNICODE_STRING, CLIENT_ID */
#include <stdio.h>
#include <stdarg.h>

/* -----------------------------------------------------------------------
 *  PORT_MESSAGE  –  not provided by winternl.h in MSVC
 * --------------------------------------------------------------------- */
#ifndef _PORT_MESSAGE_DEFINED
#define _PORT_MESSAGE_DEFINED

typedef SHORT CSHORT;

typedef struct _PORT_MESSAGE {
    union {
        struct {
            CSHORT DataLength;
            CSHORT TotalLength;
        } s1;
        ULONG Length;
    } u1;
    union {
        struct {
            CSHORT Type;
            CSHORT DataInfoOffset;
        } s2;
        ULONG ZeroInit;
    } u2;
    union {
        CLIENT_ID ClientId;
        double   DoNotUseThisField;
    };
    ULONG MessageId;
    union {
        SIZE_T ClientViewSize;
        ULONG  CallbackId;
    };
} PORT_MESSAGE, *PPORT_MESSAGE;

#endif /* _PORT_MESSAGE_DEFINED */

/* -----------------------------------------------------------------------
 *  ALPC Port Attribute Flags (Flags field of ALPC_PORT_ATTRIBUTES)
 * --------------------------------------------------------------------- */
#define ALPC_PORFLG_NONE                 0x00000000
#define ALPC_PORFLG_ALLOW_LPC_REQUESTS  0x00020000  /* also accept old-style LPC */
#define ALPC_PORFLG_WAITABLE_PORT        0x00040000  /* port can be waited on      */
#define ALPC_PORFLG_SYSTEM_PROCESS       0x00100000

/* -----------------------------------------------------------------------
 *  ALPC Message Send/Receive Flags (Flags field of NtAlpcSendWaitReceivePort)
 * --------------------------------------------------------------------- */
#define ALPC_MSGFLG_NONE                 0x00000000
#define ALPC_MSGFLG_REPLY_MESSAGE        0x00000001
#define ALPC_MSGFLG_LPC_MODE             0x00000002  /* compatibility      */
#define ALPC_MSGFLG_RELEASE_MESSAGE      0x00010000
#define ALPC_MSGFLG_SYNC_REQUEST         0x00020000  /* request + wait for reply */
#define ALPC_MSGFLG_ASYNC_REQUEST        0x00040000  /* send-only, no wait       */
#define ALPC_MSGFLG_WAIT_USER_MODE       0x00100000
#define ALPC_MSGFLG_WAIT_ALERTABLE       0x00200000

/* -----------------------------------------------------------------------
 *  LPC/ALPC Message Types  (PORT_MESSAGE.u2.s2.Type low bits)
 * --------------------------------------------------------------------- */
#define LPC_REQUEST                      0x0001
#define LPC_REPLY                        0x0002
#define LPC_DATAGRAM                     0x0003
#define LPC_LOST_REPLY                   0x0004
#define LPC_PORT_CLOSED                  0x0005
#define LPC_CLIENT_DIED                  0x0006
#define LPC_EXCEPTION                    0x0007
#define LPC_DEBUG_EVENT                  0x0008
#define LPC_ERROR_EVENT                  0x0009
#define LPC_CONNECTION_REQUEST           0x000A

/* Kernel sets bit 0x8000 on kernel-mode senders; strip it to get the base type */
#define MSG_TYPE(msg)   ((USHORT)((msg).u2.s2.Type & 0x07FF))

/* -----------------------------------------------------------------------
 *  ALPC_PORT_ATTRIBUTES
 *  Passed to NtAlpcCreatePort / NtAlpcConnectPort
 * --------------------------------------------------------------------- */
typedef struct _ALPC_PORT_ATTRIBUTES {
    ULONG                          Flags;
    SECURITY_QUALITY_OF_SERVICE    SecurityQos;
    SIZE_T                         MaxMessageLength;
    SIZE_T                         MemoryBandwidth;
    SIZE_T                         MaxPoolUsage;
    SIZE_T                         MaxSectionSize;
    SIZE_T                         MaxViewSize;
    SIZE_T                         MaxTotalSectionSize;
    ULONG                          DupObjectTypes;
#ifdef _WIN64
    ULONG                          Reserved;   /* alignment pad on 64-bit */
#endif
} ALPC_PORT_ATTRIBUTES, *PALPC_PORT_ATTRIBUTES;

/* -----------------------------------------------------------------------
 *  ALPC_MESSAGE_ATTRIBUTES  (optional per-message metadata)
 *  We leave this NULL for the basic server/client demo.
 * --------------------------------------------------------------------- */
typedef struct _ALPC_MESSAGE_ATTRIBUTES {
    ULONG AllocatedAttributes;
    ULONG ValidAttributes;
} ALPC_MESSAGE_ATTRIBUTES, *PALPC_MESSAGE_ATTRIBUTES;

/* -----------------------------------------------------------------------
 *  NT Function typedefs  (resolved at runtime from ntdll.dll)
 * --------------------------------------------------------------------- */

/* Create a named ALPC server port */
typedef NTSTATUS (NTAPI *fnNtAlpcCreatePort)(
    _Out_    PHANDLE               PortHandle,
    _In_opt_ POBJECT_ATTRIBUTES    ObjectAttributes,
    _In_opt_ PALPC_PORT_ATTRIBUTES PortAttributes
);

/* Client connects to a named ALPC port */
typedef NTSTATUS (NTAPI *fnNtAlpcConnectPort)(
    _Out_    PHANDLE               PortHandle,
    _In_     PUNICODE_STRING       PortName,
    _In_opt_ POBJECT_ATTRIBUTES    ObjectAttributes,
    _In_opt_ PALPC_PORT_ATTRIBUTES PortAttributes,
    _In_     ULONG                 Flags,
    _In_opt_ PSID                  RequiredServerSid,
    _Inout_opt_ PPORT_MESSAGE      ConnectionMessage,
    _Inout_opt_ PSIZE_T            ConnectMessageSize,
    _In_opt_ PALPC_MESSAGE_ATTRIBUTES OutMessageAttributes,
    _In_opt_ PALPC_MESSAGE_ATTRIBUTES InMessageAttributes,
    _In_opt_ PLARGE_INTEGER        Timeout
);

/*
 * The core ALPC syscall – used for:
 *   send-only  : SendMessage != NULL, ReceiveMessage == NULL
 *   recv-only  : SendMessage == NULL, ReceiveMessage != NULL  (blocking)
 *   send+recv  : both non-NULL + ALPC_MSGFLG_SYNC_REQUEST     (request-reply)
 */
typedef NTSTATUS (NTAPI *fnNtAlpcSendWaitReceivePort)(
    _In_     HANDLE                PortHandle,
    _In_     ULONG                 Flags,
    _In_opt_ PPORT_MESSAGE         SendMsg,
    _Inout_opt_ PALPC_MESSAGE_ATTRIBUTES SendMsgAttributes,
    _Out_opt_ PPORT_MESSAGE        ReceiveMessage,
    _Inout_opt_ PSIZE_T            BufferLength,
    _Inout_opt_ PALPC_MESSAGE_ATTRIBUTES ReceiveMessageAttributes,
    _In_opt_ PLARGE_INTEGER        Timeout
);

/* Server accepts (or rejects) an incoming connection request */
typedef NTSTATUS (NTAPI *fnNtAlpcAcceptConnectPort)(
    _Out_    PHANDLE               PortHandle,
    _In_     HANDLE                ConnectionPortHandle,
    _In_     ULONG                 Flags,
    _In_opt_ POBJECT_ATTRIBUTES    ObjectAttributes,
    _In_opt_ PALPC_PORT_ATTRIBUTES PortAttributes,
    _In_opt_ PVOID                 PortContext,
    _In_     PPORT_MESSAGE         ConnectionRequest,
    _Inout_opt_ PALPC_MESSAGE_ATTRIBUTES ConnectionMessageAttributes,
    _In_     BOOLEAN               AcceptConnection
);

/* Gracefully disconnect / close a comm port */
typedef NTSTATUS (NTAPI *fnNtAlpcDisconnectPort)(
    _In_ HANDLE PortHandle,
    _In_ ULONG  Flags
);

/* -----------------------------------------------------------------------
 *  Global function-pointer table (filled by ResolveAlpcFunctions)
 * --------------------------------------------------------------------- */
extern fnNtAlpcCreatePort            g_NtAlpcCreatePort;
extern fnNtAlpcConnectPort           g_NtAlpcConnectPort;
extern fnNtAlpcSendWaitReceivePort   g_NtAlpcSendWaitReceivePort;
extern fnNtAlpcAcceptConnectPort     g_NtAlpcAcceptConnectPort;
extern fnNtAlpcDisconnectPort        g_NtAlpcDisconnectPort;

/*
 * ResolveAlpcFunctions()
 * Loads all five ALPC NT functions from ntdll at runtime.
 * Returns TRUE on success, FALSE if any symbol is missing.
 */
static BOOL ResolveAlpcFunctions(void)
{
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    if (!ntdll) return FALSE;

#define RESOLVE(name) \
    g_##name = (fn##name)GetProcAddress(ntdll, #name); \
    if (!g_##name) { fprintf(stderr, "[-] Missing: %s\n", #name); return FALSE; }

    RESOLVE(NtAlpcCreatePort)
    RESOLVE(NtAlpcConnectPort)
    RESOLVE(NtAlpcSendWaitReceivePort)
    RESOLVE(NtAlpcAcceptConnectPort)
    RESOLVE(NtAlpcDisconnectPort)

#undef RESOLVE
    return TRUE;
}

/* -----------------------------------------------------------------------
 *  Shared port name and message layout
 * --------------------------------------------------------------------- */
#define PORT_NAME        L"\\RPC Control\\ALPC_Reverrsing_Port"
#define MAX_MSG_DATA     256   /* bytes of payload after the PORT_MESSAGE header */

/*
 * MY_ALPC_MESSAGE – our wire format.
 *
 *  [PORT_MESSAGE header (28 / 40 bytes)] [Data[MAX_MSG_DATA]]
 *
 *  Before sending, always set:
 *    msg.Header.u1.s1.TotalLength = sizeof(MY_ALPC_MESSAGE);
 *    msg.Header.u1.s1.DataLength  = sizeof(MY_ALPC_MESSAGE) - sizeof(PORT_MESSAGE);
 */
typedef struct _MY_ALPC_MESSAGE {
    PORT_MESSAGE Header;
    CHAR         Data[MAX_MSG_DATA];
} MY_ALPC_MESSAGE, *PMY_ALPC_MESSAGE;

/* Helper: zero a message and set the two mandatory length fields */
static inline void InitMsg(PMY_ALPC_MESSAGE msg)
{
    ZeroMemory(msg, sizeof(*msg));
    msg->Header.u1.s1.TotalLength = (SHORT)sizeof(MY_ALPC_MESSAGE);
    msg->Header.u1.s1.DataLength  = (SHORT)(sizeof(MY_ALPC_MESSAGE) - sizeof(PORT_MESSAGE));
}

/* Convenience printf with [TAG] prefix */
static inline void Log(const char *tag, const char *fmt, ...)
{
    va_list ap;
    printf("[%s] ", tag);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
}
