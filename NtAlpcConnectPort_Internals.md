# NtAlpcConnectPort Internals — The Client-Server Handshake

> **What this document covers:** A complete trace of what happens behind the scenes when our client calls `NtAlpcConnectPort` — from the initial syscall to the three-port architecture being fully established.  
> **Setup:** WinDbg kernel debugger attached to a VM. Custom ALPC server + client binaries for testing.  
> **Prerequisite:** The server has already created the **Connection Port** via `NtAlpcCreatePort` (see `NtAlpcCreatePort_Internals.md`).

---

## The Three ALPC Ports

Before diving in, here's what the handshake creates:

| Port | Created When | Created By | Role |
|------|-------------|-----------|------|
| **Connection Port** | Server calls `NtAlpcCreatePort` | `AlpcpCreateConnectionPort` | Named port, registered in Object Manager. Acts as the lobby — all clients find and connect through this. |
| **Client Communication Port** | Client calls `NtAlpcConnectPort` | `AlpcpCreateClientPort` | Client's private endpoint. Messages sent by the client go through this port. |
| **Server Communication Port** | Server calls `NtAlpcAcceptConnectPort` | `AlpcpAcceptConnectPort` | Server's private endpoint for this specific client. Paired with the Client Communication Port. |

---

## Step 1 — Client Enters the Kernel

Our `client.c` line 158 calls:

```c
status = g_NtAlpcConnectPort(
    &commPort,          /* OUT: our comm port handle               */
    &portName,          /* server port name                        */
    NULL,               /* ObjectAttributes                        */
    &portAttr,          /* our port attributes                     */
    ALPC_MSGFLG_SYNC_REQUEST,
    NULL,               /* RequiredServerSid  – any server is fine */
    &connectMsg.Header, /* optional connect payload                */
    &connectMsgSz,      /* in/out size of connect payload          */
    NULL,               /* OutMessageAttributes                    */
    NULL,               /* InMessageAttributes                     */
    &timeout            /* max wait for server to accept           */
);
```

We set `bp nt!NtAlpcConnectPort` and the breakpoint fires.

### Call Stack — Proving the Path

![Call stack at NtAlpcConnectPort — ALPC_Client!main line 158](image-9.png)

```
#00  nt!NtAlpcConnectPort                  ← WE ARE HERE
#01  nt!KiSystemServiceCopyEnd+0x28        ← syscall dispatcher
#02  ntdll!NtAlpcConnectPort+0x14          ← ntdll stub (syscall)
#03  ALPC_Client!main+0x2c4 [client.c @ 158]  ← OUR CODE
```

---

## Step 2 — NtAlpcConnectPort Is Just a Wrapper

![uf + uf/c of NtAlpcConnectPort — wrapper calling AlpcpConnectPort](image-10.png)

Just like `NtAlpcCreatePort`, this kernel function does no real work. It copies all 11 parameters from the user-mode stack into the kernel stack frame and calls:

```
call nt!AlpcpConnectPort
ret
```

All the logic is in `AlpcpConnectPort`.

---

## Step 3 — AlpcpConnectPort: The Master Function

![uf /c AlpcpConnectPort — all internal calls](image-11.png)

```
AlpcpConnectPort
  │
  │  ① memset                           → zero local buffers
  │  ② SeCaptureSecurityDescriptor      → capture security descriptor from user-mode
  │  ③ SeCaptureSid                     → capture SID (we passed NULL = any server)
  │
  │  ④ AlpcpCreateClientPort            ← CREATES THE CLIENT COMMUNICATION PORT
  │  ⑤ AlpcpProcessConnectionRequest    ← HANDSHAKE WITH SERVER
  │
  │  ⑥ ObfDereferenceObject             → cleanup references
  │  ⑦ SeReleaseSecurityDescriptor      → free captured security descriptor
  │  ⑧ KeLeaveCriticalRegionThread      → re-enable APCs
  │  ⑨ _security_check_cookie           → stack canary
  │  ⑩ SeReleaseSid                     → free captured SID
  │  ⑪ NtClose                          → error path only — close partial handle
  │
  └─ Returns NTSTATUS
```

Two functions do all the heavy lifting:
- **`AlpcpCreateClientPort`** — builds the Client Communication Port and finds the server's Connection Port
- **`AlpcpProcessConnectionRequest`** — sends the connection request to the server and waits

---

## Step 4 — AlpcpCreateClientPort: Building the Client Communication Port

![uf /c AlpcpCreateClientPort — 20+ internal calls](image-12.png)

This function creates a brand new `_ALPC_PORT` kernel object for the client:

```
AlpcpCreateClientPort
  │
  │  ① ObReferenceObjectByName
  │     → Looks up "\RPC Control\ALPC_Reverrsing_Port" in the Object Manager
  │     → FINDS the server's Connection Port
  │     → Takes a reference on it (prevents deletion during connect)
  │
  │  ② ExAcquirePushLockSharedEx
  │     → Shared lock on Connection Port
  │     → Multiple clients can connect simultaneously
  │
  │  ③ ObfReferenceObjectWithTag
  │     → Tagged reference for debugging — tracks who holds refs
  │
  │  ④ AlpcpCheckConnectionSecurity
  │     → SECURITY GATE — checks client's token against port security
  │     → If denied, connection fails here with STATUS_ACCESS_DENIED
  │
  │  ⑤ AlpcpCreatePort
  │     → ObCreateObjectEx internally
  │     → Allocates a new _ALPC_PORT in kernel pool
  │     → This becomes the Client Communication Port
  │
  │  ⑥ AlpcpInitializePort
  │     → Sets up all 5 message queues (Main, Pending, Large, Cancel, Direct)
  │     → Initializes semaphore, locks
  │     → Type = "Client Communication Port"
  │
  │  ⑦ AlpcpAllocateBlob
  │     → Internal tracking structure
  │
  │  ⑧ ExAcquirePushLockExclusiveEx (×2)
  │     → Exclusive lock — modifying shared state
  │     → Links Client Communication Port into Connection Port's list
  │
  │  ⑨ AlpcInitializeHandleTable
  │     → Handle table for passing handles through ALPC messages
  │
  │  ⑩ AlpcpValidateAndSetPortAttributes
  │     → Copies client's ALPC_PORT_ATTRIBUTES into the kernel object
  │
  │  ⑪ AlpcpAllocateMessage
  │     → Allocates kernel message buffer for the connect payload
  │     → Our "CONNECT from pid=..." string goes here
  │
  │  ⑫ AlpcpSetOwnerProcessPort
  │     → Sets OwnerProcess = ALPC_Client.exe's EPROCESS
  │
  │  ⑬ ObInsertObjectEx
  │     → Registers the Client Communication Port in Object Manager
  │     → Returns a HANDLE back to the client (this becomes commPort)
  │
  │  ⑭ SeCreateClientSecurity
  │     → Creates security context — server can impersonate this client later
  │
  │  ⑮ Release locks, deref objects
  │
  └─ Returns the Client Communication Port
```

### Proof: The Kernel Looks Up Our Port Name

We set a breakpoint at `AlpcpCreateClientPort+0x7d` — the exact instruction that calls `ObReferenceObjectByName` — and dumped the name string:

![Port name proof — kernel reads "\RPC Control\ALPC_Reverrsing_Port"](image-13.png)
![Port name string in memory](image-14.png)
![Full port name confirmed](image-15.png)

```
du poi(rcx+8)
\RPC Control\ALPC_Reverrsing_Port
```

**Proven:** The kernel takes the port name we passed in `client.c` and uses `ObReferenceObjectByName` to find the Connection Port object in the Object Manager namespace.

---

## Step 5 — AlpcpProcessConnectionRequest: The Handshake

After the Client Communication Port is created, `AlpcpConnectPort` calls `AlpcpProcessConnectionRequest` to actually talk to the server.

![uf /c AlpcpProcessConnectionRequest — full call chain](image-24.png)

```
AlpcpProcessConnectionRequest
  │
  │  ① memset
  │     → Zero local buffers
  │
  │  ② AlpcpProbeForWriteMessageHeader
  │  ③ AlpcpProbeAndCaptureMessageHeader
  │  ④ AlpcpProbeMessageAttributes
  │     → SAFETY: Kernel never trusts user-mode pointers
  │     → Probes that user buffers are writable, then copies them in
  │
  │  ⑤ AlpcpFormatConnectionRequest
  │     → Builds an LPC_CONNECTION_REQUEST message
  │     → Wraps our "CONNECT from pid=..." payload
  │     → Sets message type = LPC_CONNECTION_REQUEST
  │
  │  ⑥ AlpcpDispatchConnectionRequest              ← DELIVERY TO SERVER
  │     → Enqueues the connection request on the Connection Port's MainQueue
  │     → Signals the Connection Port's Semaphore
  │     → Server's ReceiveThread (blocked on NtAlpcSendWaitReceivePort) WAKES UP
  │
  │  ⑦ AlpcpReceiveSynchronousReply                ← CLIENT SLEEPS
  │     → Client thread blocks, waiting for server to accept or reject
  │     → Server sees LPC_CONNECTION_REQUEST in ReceiveThread
  │     → Server calls NtAlpcAcceptConnectPort (see Step 6)
  │     → Kernel creates Server Communication Port, links both ports
  │     → Wakes this thread with STATUS_SUCCESS or STATUS_PORT_CONNECTION_REFUSED
  │
  │  ⑧ AlpcpExposeAttributes
  │     → Expose message attributes back to client
  │  ⑨ AlpcpReadMessageData
  │     → Read server's accept reply data (if any)
  │
  │  Logging (debug/ETW):
  │     AlpcpLogConnectRequest / ConnectFail / ConnectSuccess
  │
  └─ Returns NTSTATUS
```

### We Verified: MainQueue Was Empty Before Dispatch

![MainQueue check before dispatch — Length = 0](image-17.png)
![Dispatch breakpoint hit](image-18.png)

Before `AlpcpDispatchConnectionRequest` runs, the Connection Port's `MainQueueLength = 0`. After dispatch, the connection request message sits in the queue and the server wakes up.

---

## Step 6 — Server Side: AlpcpAcceptConnectPort

Once the server's `ReceiveThread` wakes up and sees `LPC_CONNECTION_REQUEST`, our server.c line 109 calls:

```c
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
```

This enters the kernel and hits `nt!NtAlpcAcceptConnectPort`, which is another thin wrapper calling `AlpcpAcceptConnectPort`.

### Context Switch Proof

![NtAlpcAcceptConnectPort hit — process context = ALPC_Server.exe](image-19.png)

The breakpoint fires in the context of **ALPC_Server.exe** (PID 0x1620) — confirms the CPU switched to the server's thread.

### Call Stack

![Call stack at AlpcpAcceptConnectPort](image-21.png)

```
#00  nt!AlpcpAcceptConnectPort             ← WE ARE HERE
#01  nt!NtAlpcAcceptConnectPort+0x77
#02  nt!KiSystemServiceCopyEnd+0x28
#03  ntdll!NtAlpcAcceptConnectPort+0x14
```

### AlpcpAcceptConnectPort Internals — 5 Phases

This is the biggest function in the handshake — ~40 internal calls organized into 5 phases:

```
AlpcpAcceptConnectPort
  │
  │ ═══ PHASE 1: SETUP & VALIDATION ═══════════════════════════════
  │
  │  memset (×3)                         → zero local buffers
  │  AlpcpProbeAndCaptureMessageHeader   → safely capture server's reply from user-mode
  │  ExRaiseDatatypeMisalignment         → error path for bad alignment
  │  ObReferenceObjectByHandle           → converts serverPort HANDLE → _ALPC_PORT pointer
  │  AlpcpLookupMessage                  → finds the original LPC_CONNECTION_REQUEST in the queue
  │  AlpcpValidateConnectionMessage      → validates this IS a real connection request
  │
  │ ═══ PHASE 2: CREATE SERVER COMMUNICATION PORT ═════════════════
  │
  │  AlpcpCreatePort                     → allocates new _ALPC_PORT in kernel pool
  │  AlpcpInitializePort                 → initializes queues, semaphore, locks
  │  AlpcpValidateAndSetPortAttributes   → copies port attributes
  │  AlpcpSetOwnerProcessPort            → OwnerProcess = ALPC_Server.exe
  │  AlpcpReferenceBlob                  → reference the connection blob
  │
  │ ═══ PHASE 3: LINK THE PORTS TOGETHER ══════════════════════════
  │
  │  ExAcquirePushLockExclusiveEx        → exclusive lock on Connection Port
  │  KeAbPostRelease                     → lock bookkeeping
  │  AlpcpSetupMessageDataForDeferredCopy → prepare deferred message copy
  │  AlpcpCaptureAttributes              → capture message attributes
  │  ObfReferenceObject                  → take reference on Client Communication Port
  │  ObInsertObjectEx                    → register Server Communication Port → returns HANDLE
  │  AlpcpReleaseAttributes              → release captured attributes
  │
  │  WHAT HAPPENS IN THE LINK:
  │    → Server Communication Port's TargetQueuePort = Client Communication Port
  │    → Client Communication Port's TargetQueuePort = Connection Port (NOT Server Comm!)
  │    → Shared _ALPC_COMMUNICATION_INFO links both comm ports
  │    → Server Comm Port inserted into Connection Port's CommunicationsList
  │
  │ ═══ PHASE 4: WAKE THE CLIENT ══════════════════════════════════
  │
  │  PsReleaseProcessWakeCounter         → process wake management
  │  AlpcpDispatchMessage                → sends accept reply to the sleeping client thread
  │                                        (AlpcpReceiveSynchronousReply in Step 5 wakes up)
  │
  │ ═══ PHASE 5: CLEANUP & ERROR PATHS ════════════════════════════
  │
  │  ObfDereferenceObject (×2)           → release kernel references
  │  _security_check_cookie              → stack canary verification
  │  AlpcpMapLegacyPortView/RemoteView   → legacy LPC view mapping (compatibility)
  │  AlpcpCancelMessage                  → error path: cancel if accept failed
  │  AlpcpUnlockMessage                  → error path: unlock message
  │  AlpcpFlushResourcesPort             → error path: cleanup resources
  │  NtClose                             → error path: close partial handle
  │
  └─ Returns NTSTATUS to caller → server continues in ReceiveThread loop
```

---

## Step 7 — Proving the Port Architecture After Connection

### BEFORE — CommunicationsList Is Empty

We dumped `_ALPC_COMMUNICATION_INFO` on the Connection Port **before** `AlpcpAcceptConnectPort` executed:

![CommunicationInfo before accept — CommunicationsList empty](image-22.png)

```
dt nt!_ALPC_COMMUNICATION_INFO poi(ffffa784a1f9ae00+10)
   ConnectionPort          : 0xffffa784`a1f9ae00   ← points to itself
   ServerCommunicationPort : (null)
   ClientCommunicationPort : (null)
   CommunicationsList      : [bcb08818 - bcb08818] ← Flink == Blink = EMPTY LIST
```

### AFTER — The Full Port Triangle Revealed

After `pt` (step to return), we followed the `CommunicationsList` entry and found the **shared `_ALPC_COMMUNICATION_INFO`** that binds the comm pair:

![All port dumps — full triangle proven with EPROCESS names](image-23.png)

```
dt nt!_ALPC_COMMUNICATION_INFO (0xffffd084`bcb08818-18)
   ConnectionPort          : 0xffffa784`a1f9ae00  ← Connection Port
   ServerCommunicationPort : 0xffffa784`9b9a1770  ← Server Communication Port
   ClientCommunicationPort : 0xffffa784`a13d6070  ← Client Communication Port
   CommunicationsList      : [bcb09598 - bcb09598] ← links back to Connection Port's list head
   CloseMessage            : 0xffffd084`bce07170  ← pre-allocated disconnect message
```

### Verifying Every Port's Owner and Target

```
Server Communication Port (9b9a1770):
   OwnerProcess     = 0xffffa784`9d3020c0  → ALPC_Server.exe  ✓
   TargetQueuePort  = 0xffffa784`a13d6070  → Client Communication Port ✓

Client Communication Port (a13d6070):
   OwnerProcess     = 0xffffa784`a2f3d180  → ALPC_Client.exe  ✓
   TargetQueuePort  = 0xffffa784`a1f9ae00  → Connection Port  ✓  (NOT Server Comm!)

EPROCESS confirmed:
   dt nt!_EPROCESS 0xffffa784`a2f3d180 ImageFileName → "ALPC_Client.ex"  ✓
```

---

## Step 8 — The Critical Architecture: Why TargetQueuePort Is Asymmetric

The most important finding: **TargetQueuePort is NOT symmetrical.**

```
Server Communication Port ──TargetQueuePort──► Client Communication Port
                                                 (direct reply — only THIS client gets it)

Client Communication Port ──TargetQueuePort──► Connection Port
                                                 (multiplexed — goes to the shared queue)
```

### Why This Design?

```
                       ┌─ Client A sends ──TargetQueuePort──┐
                       │                                     ▼
Connection Port ◄──────┤                              MainQueue (shared)
  (server waits here)  │                                     ▲
                       ├─ Client B sends ──TargetQueuePort──┘
                       │                                     ▲
                       └─ Client C sends ──TargetQueuePort──┘

Server ReceiveThread wakes: "I got a message. Who sent it?"
   → reads PORT_MESSAGE.ClientId → knows which client
   → replies through Server Communication Port for THAT client
   → TargetQueuePort → goes directly to THAT Client Communication Port only
```

**All client messages funnel into ONE queue** on the Connection Port. That's how a single `ReceiveThread` can serve many clients. But **replies are targeted** — each server-client pair has its own Server Communication Port that points directly at the specific Client Communication Port.

---

## The Complete Connection Timeline

```
BEFORE:  1 port (Connection Port — server created it)

  Client (ALPC_Client.exe)        Kernel                           Server (ALPC_Server.exe)
  ────────────────────────        ──────                           ──────────────────────────
  NtAlpcConnectPort()
    ↓
    AlpcpCreateClientPort
      ObReferenceObjectByName ── finds Connection Port by name
      AlpcpCheckConnectionSecurity ── access check passes
      AlpcpCreatePort ──────────► Client Communication Port born
      ObInsertObjectEx ─────────► client gets HANDLE (commPort)
    ↓
    AlpcpProcessConnectionRequest
      AlpcpFormatConnectionRequest ── wraps "CONNECT from pid=..."
      AlpcpDispatchConnectionRequest ── enqueue on Connection Port
                                        signal Semaphore
                                                                    ReceiveThread wakes!
      AlpcpReceiveSynchronousReply                                  sees LPC_CONNECTION_REQUEST
         (CLIENT THREAD SLEEPS)                                     ↓
                                                                    NtAlpcAcceptConnectPort()
                                                                      ↓
                                                                      AlpcpAcceptConnectPort
                                                                        AlpcpCreatePort ─► Server Comm Port born
                                                                        AlpcpInitializePort
                                                                        LINK: set TargetQueuePort both ways
                                                                        LINK: shared _ALPC_COMMUNICATION_INFO
                                                                        INSERT into CommunicationsList
                                                                        ObInsertObjectEx ─► server gets HANDLE
                                                                        AlpcpDispatchMessage ─── wake client
         (CLIENT THREAD WAKES) ◄──────────────────────────────────────── accept signal
      ← STATUS_SUCCESS
    ↓
  commPort = valid HANDLE ✓

AFTER:  3 ports total

  Connection Port (a1f9ae00)                     Owner: ALPC_Server.exe
    ├─ CommunicationInfo (bcb09580)
    │    └─ CommunicationsList ──► Shared CommunicationInfo (bcb08800)
    │                                ├─ ServerCommunicationPort → 9b9a1770
    │                                ├─ ClientCommunicationPort → a13d6070
    │                                └─ CloseMessage → bce07170
    │
    │   Server Communication Port (9b9a1770)     Owner: ALPC_Server.exe
    │     └─ TargetQueuePort → a13d6070 (Client Communication Port)
    │
    │   Client Communication Port (a13d6070)     Owner: ALPC_Client.exe
    │     └─ TargetQueuePort → a1f9ae00 (Connection Port — multiplexed)
    │
    └── If more clients connect, more pairs chain into CommunicationsList
```

---

## Key Takeaways

1. **Connection Port** is the named lobby — created once by the server, shared by all clients
2. **Client Communication Port** is created by `AlpcpCreateClientPort` BEFORE the server even knows about the connection
3. **Server Communication Port** is created by `AlpcpAcceptConnectPort` to complete the pair
4. Both comm ports share a **single `_ALPC_COMMUNICATION_INFO`** that tracks the pairing and links back to the Connection Port
5. The Connection Port's `CommunicationsList` tracks ALL connected client pairs — enabling client enumeration
6. **TargetQueuePort is asymmetric** — clients send to the shared Connection Port queue (multiplexing), server replies go directly to the specific client (targeted delivery)
7. The **CloseMessage** is pre-allocated at connection time — ready for when either side disconnects

---

*Next: Trace NtAlpcSendWaitReceivePort — how messages flow through the double-buffer copy mechanism.*
