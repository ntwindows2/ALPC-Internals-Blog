/*
 * client.c  –  Async ALPC Client
 *
 * Architecture
 * ────────────
 *  main()
 *    1. Resolve NT functions from ntdll
 *    2. Connect to the server port  (synchronous – required by ALPC protocol)
 *    3. Spawn SendThread, passing the comm port handle
 *    4. Wait on SendThread (or continue doing other work)
 *
 *  SendThread()
 *    Sends SEND_COUNT messages asynchronously.
 *    Each call to NtAlpcSendWaitReceivePort:
 *      SendMessage    = our MY_ALPC_MESSAGE    → write it to the server
 *      ReceiveMessage = NULL                   → we do NOT wait for a reply
 *    This returns as soon as the kernel enqueues the message – true async.
 *
 * Build (MSVC Developer Prompt):
 *   cl client.c /Fe:client.exe /nologo
 *
 * Build (MinGW):
 *   gcc client.c -o client.exe
 */

#include "../../alpc_defs.h"

/* -----------------------------------------------------------------------
 *  Define function-pointer globals (declared extern in alpc_defs.h)
 *  (also defined in server.c – compile them separately, never together)
 * --------------------------------------------------------------------- */
fnNtAlpcCreatePort            g_NtAlpcCreatePort          = NULL;
fnNtAlpcConnectPort           g_NtAlpcConnectPort          = NULL;
fnNtAlpcSendWaitReceivePort   g_NtAlpcSendWaitReceivePort  = NULL;
fnNtAlpcAcceptConnectPort     g_NtAlpcAcceptConnectPort    = NULL;
fnNtAlpcDisconnectPort        g_NtAlpcDisconnectPort       = NULL;

/* How many async messages the send thread fires */
#define SEND_COUNT 5

/* -----------------------------------------------------------------------
 *  SendThread  –  fire-and-forget message sender
 *
 *  lpParam : the client communication port HANDLE (from NtAlpcConnectPort)
 * --------------------------------------------------------------------- */
static DWORD WINAPI SendThread(LPVOID lpParam)
{
    HANDLE          commPort = (HANDLE)lpParam;
    NTSTATUS        status;
    MY_ALPC_MESSAGE sendMsg;
    int             i;

    Log("CLIENT", "Send thread started (tid=%lu)\n", GetCurrentThreadId());

    for (i = 1; i <= SEND_COUNT; i++)
    {
        /* Build the message */
        InitMsg(&sendMsg);
        _snprintf_s(sendMsg.Data, sizeof(sendMsg.Data), _TRUNCATE,
                    "Hello from client! message #%d (async)", i);

        /*
         * Async fire-and-forget send:
         *
         *   Flags          = ALPC_MSGFLG_NONE
         *                    (no ALPC_MSGFLG_SYNC_REQUEST → no reply wait)
         *   SendMessage    = &sendMsg   → the data we are pushing
         *   ReceiveMessage = NULL       → we do NOT block for a reply
         *   Timeout        = NULL       → N/A since we're not waiting
         *
         * The kernel enqueues the message on the server's recv queue and
         * returns STATUS_SUCCESS immediately.
         */
        status = g_NtAlpcSendWaitReceivePort(
            commPort,
            ALPC_MSGFLG_NONE,
            &sendMsg.Header,   /* SendMessage                    */
            NULL,              /* SendMessageAttributes          */
            NULL,              /* ReceiveMessage  – nothing      */
            NULL,              /* BufferLength    – nothing      */
            NULL,              /* ReceiveMessageAttributes       */
            NULL               /* Timeout         – N/A          */
        );

        if (NT_SUCCESS(status))
            Log("CLIENT", "Sent msg #%d → \"%s\"\n", i, sendMsg.Data);
        else
            Log("CLIENT", "Send #%d failed: 0x%08X\n", i, status);

        /* Simulate the client doing other work between sends */
        Sleep(300);
    }

    Log("CLIENT", "Send thread done – all %d messages dispatched\n", SEND_COUNT);
    return 0;
}

/* -----------------------------------------------------------------------
 *  main
 * --------------------------------------------------------------------- */
int main(void)
{
    NTSTATUS            status;
    HANDLE              commPort    = NULL;
    HANDLE              hThread     = NULL;
    UNICODE_STRING      portName;
    OBJECT_ATTRIBUTES   objAttr;
    ALPC_PORT_ATTRIBUTES portAttr;
    MY_ALPC_MESSAGE     connectMsg;   /* optional connect payload */
    SIZE_T              connectMsgSz;

    /*
     * Connection timeout: 5 seconds.
     * Negative 100-ns units → relative time in Windows.
     */
    LARGE_INTEGER timeout;
    timeout.QuadPart = -50000000LL;  /* -5 s in 100-ns ticks */

    printf("=== ALPC Client (async) ===\n");

    /* 1. Resolve ntdll functions */
    if (!ResolveAlpcFunctions())
    {
        fprintf(stderr, "[-] Failed to resolve ALPC functions\n");
        return 1;
    }
    Log("CLIENT", "NT ALPC functions resolved\n");

    /* 2. Port name */
    portName.Buffer        = (PWSTR)PORT_NAME;
    portName.Length        = (USHORT)(wcslen(PORT_NAME) * sizeof(WCHAR));
    portName.MaximumLength = portName.Length + sizeof(WCHAR);

    InitializeObjectAttributes(&objAttr, NULL, 0, NULL, NULL);

    /* 3. Port attributes (must match or be compatible with server) */
    ZeroMemory(&portAttr, sizeof(portAttr));
    portAttr.Flags            = ALPC_PORFLG_NONE;
    portAttr.MaxMessageLength = sizeof(MY_ALPC_MESSAGE);
    portAttr.SecurityQos.Length              = sizeof(SECURITY_QUALITY_OF_SERVICE);
    portAttr.SecurityQos.ImpersonationLevel  = SecurityAnonymous;
    portAttr.SecurityQos.ContextTrackingMode = SECURITY_STATIC_TRACKING;
    portAttr.SecurityQos.EffectiveOnly       = TRUE;

    /*
     * 4. Build an optional connect message.
     *    The server receives this as part of the LPC_CONNECTION_REQUEST.
     *    We send a small greeting so the server can see who connected.
     */
    InitMsg(&connectMsg);
    _snprintf_s(connectMsg.Data, sizeof(connectMsg.Data), _TRUNCATE,
                "CONNECT from pid=%lu", GetCurrentProcessId());
    connectMsgSz = sizeof(connectMsg);

    /* 5. Connect  (synchronous – ALPC always requires a sync handshake) */
    Log("CLIENT", "Connecting to %ls ...\n", PORT_NAME);

    status = g_NtAlpcConnectPort(
        &commPort,          /* OUT: our comm port handle               */
        &portName,          /* server port name                        */
        NULL,               /* ObjectAttributes                        */
        &portAttr,          /* our port attributes                     */
        ALPC_MSGFLG_SYNC_REQUEST, /* connection itself is synchronous  */
        NULL,               /* RequiredServerSid  – any server is fine */
        &connectMsg.Header, /* optional connect payload                */
        &connectMsgSz,      /* in/out size of connect payload          */
        NULL,               /* OutMessageAttributes                    */
        NULL,               /* InMessageAttributes                     */
        &timeout            /* max wait for server to accept           */
    );

    if (!NT_SUCCESS(status))
    {
        fprintf(stderr, "[-] NtAlpcConnectPort failed: 0x%08X\n", status);
        fprintf(stderr, "    Is server.exe running?\n");
        return 1;
    }
    Log("CLIENT", "Connected!  (commPort=0x%p)\n", commPort);

    /* 6. Spawn the async send thread */
    hThread = CreateThread(NULL, 0, SendThread, commPort, 0, NULL);
    if (!hThread)
    {
        fprintf(stderr, "[-] CreateThread failed: %lu\n", GetLastError());
        CloseHandle(commPort);
        return 1;
    }
    Log("CLIENT", "Async send thread spawned – main thread is free\n");

    /*
     * Main thread could do independent work here.
     * For the demo we just wait for all sends to complete.
     */
    WaitForSingleObject(hThread, INFINITE);

    CloseHandle(hThread);

    /* 7. Graceful disconnect */
    if (g_NtAlpcDisconnectPort)
        g_NtAlpcDisconnectPort(commPort, 0);

    CloseHandle(commPort);
    Log("CLIENT", "Disconnected. Done.\n");
    return 0;
}
