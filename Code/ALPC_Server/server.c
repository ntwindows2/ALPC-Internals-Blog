/*
 * server.c  –  Async ALPC Server
 *
 * Architecture
 * ────────────
 *  main()
 *    1. Resolve NT functions from ntdll
 *    2. Create named ALPC server port  (\RPC Control\MyALPCPort)
 *    3. Spawn ReceiveThread
 *    4. Block on ReceiveThread (or do other work here)
 *
 *  ReceiveThread()
 *    Loops forever on NtAlpcSendWaitReceivePort(SendMsg=NULL) → blocking recv.
 *    Dispatches by message type:
 *      LPC_CONNECTION_REQUEST  → accept the connection
 *      LPC_PORT_CLOSED /
 *      LPC_CLIENT_DIED         → log disconnect
 *      anything else           → treat as data, print payload
 *
 * Build (MSVC Developer Prompt):
 *   cl server.c /Fe:server.exe /nologo
 *
 * Build (MinGW):
 *   gcc server.c -o server.exe
 */

#include "../alpc_defs.h"

/* -----------------------------------------------------------------------
 *  Define function-pointer globals (declared extern in alpc_defs.h)
 * --------------------------------------------------------------------- */
fnNtAlpcCreatePort            g_NtAlpcCreatePort          = NULL;
fnNtAlpcConnectPort           g_NtAlpcConnectPort          = NULL;
fnNtAlpcSendWaitReceivePort   g_NtAlpcSendWaitReceivePort  = NULL;
fnNtAlpcAcceptConnectPort     g_NtAlpcAcceptConnectPort    = NULL;
fnNtAlpcDisconnectPort        g_NtAlpcDisconnectPort       = NULL;

/* -----------------------------------------------------------------------
 *  ReceiveThread  –  async message pump
 *
 *  lpParam : the server connection port HANDLE (cast from void*)
 * --------------------------------------------------------------------- */
static DWORD WINAPI ReceiveThread(LPVOID lpParam)
{
    HANDLE      serverPort  = (HANDLE)lpParam;
    HANDLE      commPort    = NULL;   /* per-client communication port     */
    NTSTATUS    status;
    MY_ALPC_MESSAGE recvMsg;
    SIZE_T      bufLen;
    USHORT      msgType;
    ULONG       msgCount    = 0;

    Log("SERVER", "Receive thread started (tid=%lu)\n", GetCurrentThreadId());

    for (;;)
    {
        ZeroMemory(&recvMsg, sizeof(recvMsg));
        bufLen = sizeof(recvMsg);

        /*
         * Blocking receive:
         *   SendMessage          = NULL  → we have nothing to send right now
         *   SendMessageAttributes = NULL
         *   ReceiveMessage       = &recvMsg  → kernel fills this
         *   BufferLength         = &bufLen
         *   Timeout              = NULL  → wait forever
         *
         * The call returns when:
         *   a) a client sends a connection request
         *   b) a connected client sends a data message
         *   c) a client disconnects
         */
        status = g_NtAlpcSendWaitReceivePort(
            serverPort,      /* port we created in main()              */
            ALPC_MSGFLG_NONE,
            NULL,            /* SendMessage  – nothing to send         */
            NULL,            /* SendMessageAttributes                  */
            &recvMsg.Header, /* ReceiveMessage – kernel writes here    */
            &bufLen,
            NULL,            /* ReceiveMessageAttributes               */
            NULL             /* Timeout – block indefinitely           */
        );

        if (!NT_SUCCESS(status))
        {
            Log("SERVER", "NtAlpcSendWaitReceivePort failed: 0x%08X\n", status);
            break;
        }

        msgType = MSG_TYPE(recvMsg.Header);

        switch (msgType)
        {
        /* ── Someone is trying to connect ────────────────────────── */
        case LPC_CONNECTION_REQUEST:
        {
            Log("SERVER", "Connection request received (pid=%lu)\n",
                (ULONG)recvMsg.Header.ClientId.UniqueProcess);

            /*
             * NtAlpcAcceptConnectPort:
             *   Returns a new per-client comm port in commPort.
             *   Last argument TRUE  = accept.
             *                FALSE = reject.
             *
             * We pass NULL for ObjectAttributes and PortAttributes
             * to inherit the server port's security settings.
             */
            status = g_NtAlpcAcceptConnectPort(
                &commPort,          /* OUT: new comm port handle          */
                serverPort,         /* the connection port                */
                ALPC_MSGFLG_NONE,
                NULL,               /* ObjectAttributes  (inherit)        */
                NULL,               /* PortAttributes    (inherit)        */
                NULL,               /* PortContext                        */
                &recvMsg.Header,    /* the original connection request    */
                NULL,               /* ConnectionMessageAttributes        */
                TRUE                /* TRUE = accept                      */
            );

            if (NT_SUCCESS(status))
                Log("SERVER", "Connection accepted  (commPort=0x%p)\n", commPort);
            else
                Log("SERVER", "AcceptConnectPort failed: 0x%08X\n", status);

            break;
        }

        /* ── Client disconnected cleanly ─────────────────────────── */
        case LPC_PORT_CLOSED:
            Log("SERVER", "Port closed by client (pid=%lu)\n",
                (ULONG)recvMsg.Header.ClientId.UniqueProcess);
            break;

        /* ── Client process exited ───────────────────────────────── */
        case LPC_CLIENT_DIED:
            Log("SERVER", "Client died (pid=%lu)\n",
                (ULONG)recvMsg.Header.ClientId.UniqueProcess);
            break;

        /* ── Data message (our async payload) ────────────────────── */
        default:
        {
            msgCount++;
            /*
             * DataLength tells us how many bytes the client put after
             * the PORT_MESSAGE header.  NULL-terminate defensively.
             */
            USHORT dataLen = recvMsg.Header.u1.s1.DataLength;
            if (dataLen >= MAX_MSG_DATA)
                dataLen = MAX_MSG_DATA - 1;
            recvMsg.Data[dataLen] = '\0';

            Log("SERVER", "[msg #%lu | type=0x%04X | %u bytes] \"%s\"\n",
                msgCount, msgType, dataLen, recvMsg.Data);
            break;
        }
        } /* switch */
    } /* for */

    Log("SERVER", "Receive thread exiting\n");
    return 0;
}

/* -----------------------------------------------------------------------
 *  main
 * --------------------------------------------------------------------- */
int main(void)
{
    NTSTATUS            status;
    HANDLE              serverPort  = NULL;
    HANDLE              hThread     = NULL;
    UNICODE_STRING      portName;
    OBJECT_ATTRIBUTES   objAttr;
    ALPC_PORT_ATTRIBUTES portAttr;

    printf("=== ALPC Server (async) ===\n");

    /* 1. Resolve ntdll functions */
    if (!ResolveAlpcFunctions())
    {
        fprintf(stderr, "[-] Failed to resolve ALPC functions\n");
        return 1;
    }
    Log("SERVER", "NT ALPC functions resolved\n");

    /* 2. Build UNICODE_STRING for the port name */
    portName.Buffer        = (PWSTR)PORT_NAME;
    portName.Length        = (USHORT)(wcslen(PORT_NAME) * sizeof(WCHAR));
    portName.MaximumLength = portName.Length + sizeof(WCHAR);

    /* 3. OBJECT_ATTRIBUTES – NULL SecurityDescriptor → default DACL */
    InitializeObjectAttributes(&objAttr, &portName, 0, NULL, NULL);

    /* 4. Port attributes
     *    MaxMessageLength must cover our full MY_ALPC_MESSAGE struct.
     *    SecurityQos is required; ImpersonationLevel = Anonymous so
     *    clients cannot be impersonated unexpectedly.
     */
    ZeroMemory(&portAttr, sizeof(portAttr));
    portAttr.Flags          = ALPC_PORFLG_NONE;
    portAttr.MaxMessageLength = sizeof(MY_ALPC_MESSAGE);
    portAttr.SecurityQos.Length              = sizeof(SECURITY_QUALITY_OF_SERVICE);
    portAttr.SecurityQos.ImpersonationLevel  = SecurityAnonymous;
    portAttr.SecurityQos.ContextTrackingMode = SECURITY_STATIC_TRACKING;
    portAttr.SecurityQos.EffectiveOnly       = TRUE;

    /* 5. Create the server port */
    status = g_NtAlpcCreatePort(&serverPort, &objAttr, &portAttr);
    if (!NT_SUCCESS(status))
    {
        fprintf(stderr, "[-] NtAlpcCreatePort failed: 0x%08X\n", status);
        return 1;
    }
    Log("SERVER", "Port created: %ls  (handle=0x%p)\n", PORT_NAME, serverPort);

    /* 6. Spawn the async receive thread */
    hThread = CreateThread(NULL, 0, ReceiveThread, serverPort, 0, NULL);
    if (!hThread)
    {
        fprintf(stderr, "[-] CreateThread failed: %lu\n", GetLastError());
        CloseHandle(serverPort);
        return 1;
    }
    Log("SERVER", "Async receive thread spawned\n");
    Log("SERVER", "Main thread is free waiting for receive thread to exit...\n");

    /*
     * Main thread can do independent work here.
     * For this demo we just join the thread.
     */
    WaitForSingleObject(hThread, INFINITE);

    CloseHandle(hThread);
    CloseHandle(serverPort);
    return 0;
}
