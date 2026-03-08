# NtAlpcSendWaitReceivePort Internals — The Double-Buffer Message Flow

> **What this document covers:** A complete trace of how ALPC messages travel from client to server — proving the double-buffer copy mechanism, walking the PendingQueue linked list, and discovering the orphaned message lifecycle for fire-and-forget sends.  
> **Setup:** WinDbg kernel debugger attached to a VM. Custom ALPC server + client binaries for testing.  
> **Prerequisite:** The server has created the Connection Port (`NtAlpcCreatePort_Internals.md`) and the client has connected (`NtAlpcConnectPort_Internals.md`). Three ports exist: Connection Port, Client Communication Port, Server Communication Port.

---

## The Double-Buffer Mechanism

ALPC never lets sender and receiver share a buffer. Instead, it copies the message **twice** through the kernel:

```
Client user-space buffer                Server user-space buffer
  │                                        ▲
  │ AlpcpCaptureMessageData               │ AlpcpReadMessageData
  │ (3× memcpy: header, payload, extra)   │ (2× memcpy: header, payload)
  ▼                                        │
┌─────────────────────────────────────────────┐
│     Kernel Pool — _KALPC_MESSAGE blob       │
│        (allocated by ExAllocatePool2)       │
└─────────────────────────────────────────────┘
```

This document proves each step with live WinDbg dumps.

---

## Step 1 — First Hit: Server Waiting

We set `bp nt!NtAlpcSendWaitReceivePort` and the **server's ReceiveThread** hits it first — the server is calling `NtAlpcSendWaitReceivePort` to block-wait for incoming messages.

![First hit — server ReceiveThread entering wait](image-25.png)

```
#00  nt!NtAlpcSendWaitReceivePort
#01  nt!KiSystemServiceCopyEnd+0x28
#02  ntdll!NtAlpcSendWaitReceivePort+0x14
#03  ALPC_Server!ReceiveThread+0xb1 [server.c @ 68]
```

The server passes **no send message** (SendMsg = NULL) — it's purely receiving. It will block on the Connection Port's Semaphore until a message arrives.

---

## Step 2 — uf /c NtAlpcSendWaitReceivePort: Internal Call Tree

![uf /c NtAlpcSendWaitReceivePort — internal calls](image-26.png)

```
nt!NtAlpcSendWaitReceivePort (fffff806`0f5e5e50):
  call to nt!AlpcpSendMessage              ← SEND PATH
  call to nt!AlpcpReceiveMessage           ← RECEIVE PATH
  call to nt!KeLeaveCriticalRegionThread
  call to nt!AlpcpUnlockBlob
  call to nt!AlpcpReturnMessage
  call to nt!AlpcpExposeAttributes
  ...
```

This single syscall handles **both** sending and receiving. Depending on parameters:
- If `SendMsg != NULL` → calls `AlpcpSendMessage` (client's send path)
- If `RecvMsg != NULL` → calls `AlpcpReceiveMessage` (server's receive path)
- Both can happen in one call (send then wait for reply)

---

## Step 3 — Second Hit: Client SendThread Sends a Message

We continue and the client's SendThread hits the breakpoint:

![Second hit — client SendThread sending message](image-27.png)

```
#00  nt!NtAlpcSendWaitReceivePort
#01  nt!KiSystemServiceCopyEnd+0x28
#02  ntdll!NtAlpcSendWaitReceivePort+0x14
#03  ALPC_Client!SendThread+0xd6 [client.c @ 85]
```

### Dumping the Message Header (PORT_MESSAGE at R8)

The third parameter (R8) is the send message buffer. Dump the PORT_MESSAGE header:

![PORT_MESSAGE dump at @r8](image-28.png)

```
dt nt!_PORT_MESSAGE @r8
   +0x000 u1            : ...
   +0x008 u2            : ...
   +0x00c ClientId      : _CLIENT_ID
   +0x01c MessageId     : 0
   +0x020 ClientViewSize : 0
```

### Proving the Payload String

```
da @r8+28
"Hello from client! message #1 (async)"
```

**This is the message in the CLIENT's user-space buffer** — the source of the first copy.

---

## Step 4 — BEFORE Queues: All Empty

Before the send executes, we dump all three ports' queue lengths:

![Queue lengths BEFORE send — all zeros](image-29.png)

**Connection Port** (`ffffa784a1f9ae00`):
```
MainQueueLength    : 0
PendingQueueLength : 0
```

**Client Communication Port** (`ffffa784a13d6070`):
```
MainQueueLength    : 0
PendingQueueLength : 0
```

**Server Communication Port** (`ffffa7849b9a1770`):
```
MainQueueLength    : 0
PendingQueueLength : 0
```

All queues empty. Clean slate.

---

## Step 5 — uf /c AlpcpSendMessage: The Send Path Internals

![uf /c AlpcpSendMessage — full call tree](image-30.png)

```
nt!AlpcpSendMessage (fffff806`0f5e4340):
  call to nt!AlpcpAllocateBlob               ← allocate kernel message buffer
  call to nt!memset
  call to nt!AlpcpValidateMessage            ← validate PORT_MESSAGE
  call to nt!AlpcpCaptureMessageData         ← FIRST COPY (client → kernel)
  call to nt!AlpcpDispatchNewMessage         ← route to target port
  call to nt!AlpcpCompleteDispatchMessage    ← complete delivery
  call to nt!AlpcpReceiveSynchronousReply    ← wait for reply (if sync)
  call to nt!AlpcpUnlockBlob
  call to nt!AlpcpFreeBlob
  call to nt!ExFreePoolWithTag
  ...
```

The critical function is **`AlpcpCaptureMessageData`** — where the first memcpy happens.

---

## Step 6 — uf /c AlpcpCaptureMessageData: The First Copy

![uf /c AlpcpCaptureMessageData — 3× memcpy](image-31.png)

```
nt!AlpcpCaptureMessageData (fffff806`0f5e5cc0):
  call to nt!memcpy    ← copy PORT_MESSAGE header (0x28 bytes)
  call to nt!memcpy    ← copy payload data ("Hello from client!...")
  call to nt!memcpy    ← copy extra data (attributes, if any)
  call to nt!ExAllocatePool2   ← allocate kernel pool for the blob
```

Three `memcpy` calls: header, payload, extra data. The kernel allocates a `_KALPC_MESSAGE` blob in nonpaged pool and copies the entire message from the client's user-space buffer into kernel memory.

### Call Stack Proof — Send Path in Action

![AlpcpCaptureMessageData call stack](image-33.png)

```
#00  nt!AlpcpCaptureMessageData
#01  nt!AlpcpCaptureMessageDataSafe
#02  nt!AlpcpCompleteDispatchMessage
#03  nt!AlpcpDispatchNewMessage
#04  nt!AlpcpSendMessage
#05  nt!NtAlpcSendWaitReceivePort
#06  nt!KiSystemServiceCopyEnd+0x28
#07  ntdll!NtAlpcSendWaitReceivePort+0x14
#08  ALPC_Client!SendThread [client.c @ 85]
```

**Full send call chain proven:**
```
SendThread → NtAlpcSendWaitReceivePort → AlpcpSendMessage 
  → AlpcpDispatchNewMessage → AlpcpCompleteDispatchMessage 
    → AlpcpCaptureMessageDataSafe → AlpcpCaptureMessageData (3× memcpy)
```

---

## Step 7 — AFTER Send: Direct Delivery Optimization

After the send completes, we check the Connection Port queues:

![Queue lengths AFTER send](image-34.png)

```
dt nt!_ALPC_PORT ffffa784a1f9ae00 MainQueueLength PendingQueueLength
   +0x1c0 MainQueueLength    : 0   ← STILL ZERO!
   +0x1c8 PendingQueueLength : 1   ← message tracked here
```

**MainQueue is 0!** The message was never queued in MainQueue. Why?

**Direct delivery optimization:** The server's ReceiveThread was already blocked in `WrLpcReceive` wait on the Connection Port's WaitQueue. When the kernel saw a thread already waiting, it delivered the message **directly** to that thread — bypassing MainQueue entirely.

```
SLOW PATH (no thread waiting):
  AlpcpDispatchNewMessage → insert into MainQueue → signal Semaphore → thread wakes → dequeues

FAST PATH (thread already waiting):  ← WHAT HAPPENED HERE
  AlpcpDispatchNewMessage → find waiting thread in WaitQueue → deliver directly → thread wakes
```

This is a performance optimization — avoids the queue insert/remove overhead when someone is already waiting.

---

## Step 8 — _KALPC_MESSAGE: The Kernel Blob

We dump the `_KALPC_MESSAGE` from the PendingQueue to examine the kernel's copy:

![_KALPC_MESSAGE dump](image-35.png)

```
dt nt!_KALPC_MESSAGE ffffd084b601cca0
   +0x000 Entry        : _LIST_ENTRY (linked in PendingQueue)
   +0x018 OwnerPort    : 0xffffa784`a13d6070 _ALPC_PORT  ← Client Comm Port
   +0x020 WaitingThread : (null)
   +0x028 PortQueue    : 0xffffa784`a1f9ae00 _ALPC_PORT  ← Connection Port
   +0x058 CommunicationInfo : 0xffffa784`bcb08800         ← shared pair
   +0x0f0 ExtensionBuffer : PORT_MESSAGE + payload data starts here
```

Key fields:
- **OwnerPort** = Client Communication Port — who sent this message
- **PortQueue** = Connection Port — which port's queue this message sits in
- **CommunicationInfo** = shared pair structure linking client ↔ server comm ports

---

## Step 9 — FIRST COPY PROVEN: Kernel Blob Contains the Message

![Kernel blob payload — first copy proof](image-36.png)

```
da ffffd084b601cca0+0f0+28
ffffd084`b601cdb8  "Hello from client! message #1 (async)"
```

**The client's message string is now in KERNEL POOL MEMORY** at address `ffffd084b601cdb8`. This is the output of `AlpcpCaptureMessageData` — the first copy is proven.

The offset breakdown:
- `ffffd084b601cca0` = base of `_KALPC_MESSAGE`
- `+0f0` = offset to extended buffer (PORT_MESSAGE header inside blob)
- `+28` = past the PORT_MESSAGE header to the payload data

---

## Step 10 — Walking All 5 Messages in PendingQueue

The client sends 5 fire-and-forget messages. After all 5 sends complete, PendingQueueLength = 5:

![PendingQueueLength = 5](image-40.png)

We walk the circular PendingQueue linked list by following Flink pointers:

![PendingQueue linked list dump](image-41.png)

```
PendingQueue head = Connection Port + 0x0b8 = ffffa784a1f9aeb8
  Flink → ffffd084b601cca0 (message #1)
  Blink → ffffd084b6785c60 (message #5)
```

### All 5 Kernel Blobs Proven

![Walking all 5 messages — payloads dumped](image-42.png)

| # | _KALPC_MESSAGE Address | Flink → Next | Payload |
|---|----------------------|--------------|---------|
| 1 | `ffffd084b601cca0` | `b91449d0` | `"Hello from client! message #1 (async)"` |
| 2 | `ffffd084b91449d0` | `bca5eca0` | `"Hello from client! message #2 (async)"` |
| 3 | `ffffd084bca5eca0` | `ba0f8b60` | `"Hello from client! message #3 (async)"` |
| 4 | `ffffd084ba0f8b60` | `b6785c60` | `"Hello from client! message #4 (async)"` |
| 5 | `ffffd084b6785c60` | → head | `"Hello from client! message #5 (async)"` |

All 5 messages copied from client user-space into separate `_KALPC_MESSAGE` blobs in kernel pool memory. Each blob is linked via `LIST_ENTRY` forming a circular doubly-linked list with the PendingQueue head.

---

## Step 11 — uf /c AlpcpReceiveMessage: The Receive Path

When the server calls `NtAlpcSendWaitReceivePort` with `RecvMsg != NULL`, the kernel calls `AlpcpReceiveMessage`:

![uf /c AlpcpReceiveMessage — receive path internals](image-43.png)

```
nt!AlpcpReceiveMessage (fffff806`0f5e60e0):
  call to nt!ProbeForWrite                     ← validate server buffer is writable
  call to nt!AlpcpReceiveMessagePort           ← DEQUEUE message from port's queue
  call to nt!AlpcpReadMessageData              ← SECOND COPY (kernel → server)
  call to nt!AlpcpExposeAttributes             ← expose message attributes
  call to nt!AlpcpUnlockBlob                   ← release kernel blob reference
  call to nt!AlpcpReturnMessageOnInsufficientBuffer  ← handle "buffer too small"
  call to nt!AlpcpExposeCapturedContextAttribute
  call to nt!AlpcpReceiveDirectMessagePort     ← direct message handling
  call to nt!AlpcpCancelMessage                ← cancel path
```

The mirror of the send side:

| Send Side | Receive Side | Purpose |
|-----------|-------------|---------|
| `AlpcpCaptureMessageData` | `AlpcpReadMessageData` | Copy message data |
| 3× `memcpy` (client → kernel) | 2× `memcpy` (kernel → server) | Buffer copy |
| `ExAllocatePool2` | `AlpcpUnlockBlob` | Allocate / Release blob |

---

## Step 12 — uf /c AlpcpReadMessageData: The Second Copy

```
nt!AlpcpReadMessageData (fffff806`0f5a44c8):
  call to nt!memcpy    ← copy PORT_MESSAGE header (kernel → server buffer)
  call to nt!memcpy    ← copy payload data (kernel → server buffer)
```

Two `memcpy` calls: header and payload. The kernel copies from the `_KALPC_MESSAGE` blob into the server's user-space receive buffer. After this, the server can read `"Hello from client! message #1 (async)"` in its own memory.

### Double-Buffer Mechanism — Complete Proof

```
Client buffer (user-space)     AlpcpCaptureMessageData       Kernel pool
"Hello from client!..."  ──────── 3× memcpy ──────────►  _KALPC_MESSAGE blob
                                                          "Hello from client!..."
                                                              │
Server buffer (user-space)     AlpcpReadMessageData           │
"Hello from client!..."  ◄──────── 2× memcpy ────────────────┘
```

**Both copies proven. The server printed all 5 messages in its console.**

---

## Step 13 — Server Thread State: WrLpcReceive

After the server received the messages, we check its thread states:

![Server process — 2 threads](image-43.png)

```
!process ffffa7849d3020c0 2
  THREAD ffffa784a2d5a080  WAIT: (UserRequest) UserMode Non-Alertable
    → Main thread — waiting on WaitForSingleObject

  THREAD ffffa784a29f7080  WAIT: (WrLpcReceive) UserMode Non-Alertable
    ffffa784a29f7558  Semaphore Limit 0x1
    → ReceiveThread — blocked inside NtAlpcSendWaitReceivePort
    → Waiting on Connection Port's Semaphore for next message
```

The ReceiveThread is back in `WrLpcReceive` — waiting for more messages. It consumed all 5 and went back to sleep.

---

## Step 14 — The Orphaned Message Discovery

After the server printed all 5 messages and the client exited, we check PendingQueue:

```
dt nt!_ALPC_PORT ffffa784a1f9ae00 PendingQueueLength
   +0x1c8 PendingQueueLength : 5   ← STILL 5!
```

**The messages are still in PendingQueue even though the server already read them.** Why?

### Copy ≠ Free

`AlpcpReadMessageData` copies data OUT of the kernel blob, but it does **NOT** remove the blob from PendingQueue. The kernel keeps the blob as a "receipt" in case the server sends a reply that needs to be matched to the original message.

| Location | After Server Reads | After Client Exits |
|----------|-------------------|-------------------|
| Client buffer | Valid (still running) | **FREED** (process dead) |
| Kernel blob | **STILL IN PENDINGQUEUE** | **STILL IN PENDINGQUEUE** |
| Server buffer | Contains message (overwritten on next recv) | Overwritten |

### The OwnerPort Goes NULL

```
dt nt!_KALPC_MESSAGE ffffd084b601cca0 OwnerPort
   +0x018 OwnerPort : (null)
```

When the client process terminated:
1. Kernel called `AlpcpCloseClientPort` → destroyed Client Communication Port
2. **NULLed out** OwnerPort on all messages sent through that port
3. But did **NOT** remove messages from Connection Port's PendingQueue

The blobs are **orphaned** — no owner, but still parked in a queue.

### Pool Memory Recycling — The Old Address Trap

![Client Comm Port address recycled to svchost](image-45.png)

```
dt nt!_ALPC_PORT ffffa784a13d6070 OwnerProcess
   +0x018 OwnerProcess : 0xffffa784`a17db0c0 _EPROCESS

dt nt!_EPROCESS ffffa784a17db0c0 ImageFileName
   +0x5a8 ImageFileName : "svchost.exe"
```

The address `ffffa784a13d6070` (our old Client Communication Port) now belongs to **svchost.exe**! This is kernel pool memory recycling — after the client's port was freed, the pool allocator gave that same address to a completely new ALPC port for an unrelated process. This is why OwnerPort was NULLed — to prevent a use-after-free.

### CommunicationInfo — Completely Destroyed

![CommunicationInfo structures freed](image-46.png)

```
dt nt!_ALPC_COMMUNICATION_INFO ffffa784`bcb08800
   +0x000 ConnectionPort         : ????
   +0x008 ServerCommunicationPort : ????
   +0x010 ClientCommunicationPort : ????
   → Memory read error — structure FREED
```

The shared CommunicationInfo that bound the comm port pair is gone. The Server Communication Port was also destroyed. Only the Connection Port survives (server is still running).

---

## Step 15 — Full Message Lifecycle (Fire-and-Forget)

```
┌─ ALIVE ──────────────────────────────────────────────────────┐
│  Client sends message                                        │
│  AlpcpCaptureMessageData → 3× memcpy → _KALPC_MESSAGE blob  │
│  OwnerPort = Client Comm Port                                │
│  PortQueue = Connection Port (via TargetQueuePort)           │
│  PendingQueue: 0 → 1                                        │
└──────────────────────────────────────────────────────────────┘
                              │
┌─ DELIVERED ──────────────────────────────────────────────────┐
│  Server calls NtAlpcSendWaitReceivePort (receive)            │
│  AlpcpReceiveMessagePort → dequeues from WaitQueue/MainQueue │
│  AlpcpReadMessageData → 2× memcpy → server user buffer      │
│  Server prints message ✓                                     │
│  BUT: blob stays in PendingQueue (waiting for reply)         │
│  OwnerPort = Client Comm Port (still valid)                  │
│  PendingQueue: still 1 (not drained)                         │
└──────────────────────────────────────────────────────────────┘
                              │
┌─ ORPHANED ───────────────────────────────────────────────────┐
│  Client process terminates                                   │
│  AlpcpCloseClientPort → destroys Client Comm Port            │
│  OwnerPort NULLed on all blobs (prevent use-after-free)      │
│  CommunicationInfo freed, Server Comm Port destroyed         │
│  Client Comm Port memory recycled (pool allocator reuses)    │
│  Blobs remain in Connection Port's PendingQueue              │
│  OwnerPort = NULL, PortQueue = Connection Port               │
└──────────────────────────────────────────────────────────────┘
                              │
┌─ FREED ──────────────────────────────────────────────────────┐
│  Server process terminates                                   │
│  Connection Port handle closed → ObDereferenceObject         │
│  AlpcpDeletePort walks PendingQueue → frees all blobs        │
│  PendingQueue: 5 → 0                                        │
│  Connection Port memory freed                                │
│  Everything cleaned up                                       │
└──────────────────────────────────────────────────────────────┘
```

### Why Fire-and-Forget Leaks PendingQueue

Our client uses `ALPC_MSGFLG_RELEASE_MESSAGE` with `RecvMsg = NULL` — fire-and-forget. The kernel has no way to know the server won't reply, so it keeps the `_KALPC_MESSAGE` blob in PendingQueue as a "receipt." In a normal request-reply pattern:

```
NORMAL (request-reply):
  Client sends → PendingQueue = 1
  Server replies → kernel matches reply → PendingQueue = 0  ← blob freed

FIRE-AND-FORGET:
  Client sends → PendingQueue = 1
  Server reads (no reply) → PendingQueue = 1  ← blob stays forever
  Only freed when Connection Port is destroyed
```

Production servers should reply (even with an empty acknowledgment) to drain PendingQueue and prevent kernel pool accumulation.

---

## Key Kernel Addresses (This Build)

| Function/Object | Address |
|-----------------|---------|
| `nt!NtAlpcSendWaitReceivePort` | `fffff806'0f5e5e50` |
| `nt!AlpcpSendMessage` | `fffff806'0f5e4340` |
| `nt!AlpcpCaptureMessageData` | `fffff806'0f5e5cc0` |
| `nt!AlpcpReceiveMessage` | `fffff806'0f5e60e0` |
| `nt!AlpcpReadMessageData` | `fffff806'0f5a44c8` |
| Connection Port | `ffffa784a1f9ae00` |
| Server EPROCESS | `ffffa7849d3020c0` (PID 0x1620) |
| Client EPROCESS | `ffffa784a2f3d180` (PID 0x754) |
| _KALPC_MESSAGE #1 | `ffffd084b601cca0` |

---

## Summary of Discoveries

1. **Double-buffer mechanism proven:** `AlpcpCaptureMessageData` (3× memcpy, client → kernel) and `AlpcpReadMessageData` (2× memcpy, kernel → server)

2. **Direct delivery optimization:** When a thread is already waiting in WaitQueue, the kernel delivers messages directly — MainQueue stays at 0

3. **PendingQueue tracks message lifecycle, not delivery:** Messages stay in PendingQueue even after the server reads them. Only removed on reply or port destruction

4. **Fire-and-forget orphans:** Unreplied messages become orphaned blobs (OwnerPort = NULL) when the sender exits, persisting until Connection Port teardown

5. **Pool memory recycling:** Freed port addresses are immediately reused by other ALPC ports — kernel NULLs OwnerPort to prevent use-after-free

6. **Copy ≠ Free:** `AlpcpReadMessageData` copies data to the server but does not free the kernel blob. `AlpcpUnlockBlob` handles the release, but only on message completion
