# NtAlpcCreatePort — Full Behind-the-Scenes Walkthrough

> **What this documents:** The complete journey of what happens when our ALPC server calls `NtAlpcCreatePort` — from user-mode through the syscall gate into the kernel, all the way down to the final `_ALPC_PORT` object sitting in kernel memory.
>
> Every step below was traced live using WinDbg kernel debugging against our VM running `ALPC_Server.exe`.

---

## Overview: The Layers We'll Walk Through

```
   User-Mode                              Kernel-Mode
   ─────────                              ───────────
   server.c:209                           
   g_NtAlpcCreatePort()                   
        │                                 
        ▼                                 
   ntdll!NtAlpcCreatePort    ──SYSCALL──►  nt!NtAlpcCreatePort
   (stub — just loads 0x7B                    │
    and fires syscall)                        ▼
                                          nt!AlpcpCreateConnectionPort
                                             │
                                             ├─ memset
                                             ├─ AlpcpCreatePort
                                             ├─ AlpcpInitializePort
                                             ├─ AlpcpValidateAndSetPortAttributes
                                             ├─ AlpcpSetOwnerProcessPort
                                             ├─ AlpcpAllocateBlob
                                             ├─ AlpcInitializeHandleTable
                                             ├─ ObInsertObjectEx
                                             └─ return NTSTATUS
                                          
   serverPort = HANDLE  ◄────────────────  handle returned to user-mode
```

---

## Step 1: The User-Mode Stub (ntdll!NtAlpcCreatePort)

Our `server.c` at line 209 calls `g_NtAlpcCreatePort(&serverPort, &objAttr, &portAttr)`.
That function pointer was resolved at runtime to `ntdll!NtAlpcCreatePort`.

We opened ntdll.dll in IDA and decompiled it:

![IDA Decompilation of ntdll!NtAlpcCreatePort](image.png)

**What IDA shows:**

- `result = 123` → this is `0x7B` in hex — the **System Service Number (SSN)**, an index into the kernel's SSDT
- `MEMORY[0x7FFE0308]` → reads `KUSER_SHARED_DATA.SystemCall` to check: use fast `syscall` instruction or legacy `int 2Eh`?
- On any modern x64 CPU, it always takes the `syscall` path

This function is a **6-instruction trampoline**. No logic at all. It loads `0x7B` into EAX and fires `syscall`. The CPU switches to Ring 0 and the kernel reads EAX to figure out which function to dispatch to: `SSDT[0x7B]`.

---

## Step 2: Proving the SSDT Dispatch (Syscall 0x7B → nt!NtAlpcCreatePort)

We know from IDA that the syscall number is `0x7B`. Now we **prove** which kernel function the SSDT maps it to, live in WinDbg:

![SSDT Resolution — syscall 0x7B maps to nt!NtAlpcCreatePort](image-1.png)

**What we ran:**

1. `dd /c1 kiservicetable+4*0x7B L1` → read the encoded SSDT entry at index 0x7B → got `06542000`
2. `u kiservicetable + (06542000>>>4) L1` → decode the offset and unassemble → lands on `nt!NtAlpcCreatePort` at `fffff806'0f5393a0`

**How SSDT encoding works:** entries are stored as relative offsets right-shifted by 4 bits. To decode: arithmetic right-shift by 4 (`>>>4`), add to `kiservicetable` base.

**Result:** Confirmed. Syscall `0x7B` dispatches to `nt!NtAlpcCreatePort` on our Windows build.

> **Note:** Syscall numbers change between Windows versions. `0x7B` is specific to this build.

---

## Step 3: Breakpoint on nt!NtAlpcCreatePort — The Call Stack

We set `bp nt!NtAlpcCreatePort`, ran the server, and WinDbg broke. Here's the call stack proving the full path from our code to kernel:

![Call stack — from ALPC_Server!main through syscall into nt!NtAlpcCreatePort](image-2.png)

The stack reads bottom-to-top:
```
ALPC_Server!main+0x20e [server.c @ 209]    ← our code
  → ntdll!NtAlpcCreatePort+0x14            ← ntdll stub (after syscall instruction)
    → nt!KiSystemServiceCopyEnd+0x28       ← kernel syscall dispatcher
      → nt!NtAlpcCreatePort                ← WE ARE HERE
```

This confirms the exact execution path: our code → ntdll stub → syscall → kernel function.

---

## Step 4: Disassembly of nt!NtAlpcCreatePort — Another Thin Wrapper

We ran `uf nt!NtAlpcCreatePort` to see the full function:

![uf nt!NtAlpcCreatePort — disassembly showing it's a wrapper around AlpcpCreateConnectionPort](image-3.png)

**Surprise: it's another wrapper.** All it does:

1. **Enter Critical Region** — `dec word ptr [rax+1E4h]` decrements `KTHREAD.KernelApcDisable` to prevent APCs from interrupting
2. **Call `AlpcpCreateConnectionPort`** — one single call to the private internal function that does all the real work
3. **Leave Critical Region** — calls `KeLeaveCriticalRegionThread` to re-enable APCs
4. **Return NTSTATUS** — passes back the result from `AlpcpCreateConnectionPort`

```
nt!NtAlpcCreatePort
  ├─ Enter Critical Region (disable APCs)
  ├─ call AlpcpCreateConnectionPort(...)   ← all real work here
  ├─ Leave Critical Region (re-enable APCs)
  └─ return NTSTATUS
```

So we need to go **one layer deeper**.

---

## Step 5: Inside AlpcpCreateConnectionPort — Where the Port Is Actually Built

We set `bp nt!AlpcpCreateConnectionPort`, hit it, and first confirmed the call stack:

![Call stack showing AlpcpCreateConnectionPort called from NtAlpcCreatePort](image-4.png)

Then ran `uf /c nt!AlpcpCreateConnectionPort` to list **every function it calls internally**:

![uf /c — all 10+ function calls inside AlpcpCreateConnectionPort](image-5.png)

**This is the complete recipe the kernel follows to build an ALPC port:**

| # | Call | What It Does |
|---|------|-------------|
| 1 | `nt!memset` | Zeros out a local stack buffer — clean slate |
| 2 | `nt!AlpcpCreatePort` | Calls `ObCreateObjectEx` internally → allocates the `_ALPC_PORT` kernel object in pool memory, type = "ALPC Port" |
| 3 | `nt!AlpcpInitializePort` | Sets up internals: initializes the 5 message queues (Main, Pending, Large, Cancel, Direct), the semaphore, locks, list entries, port state/type = "ConnectionPort" |
| 4 | `nt!AlpcpValidateAndSetPortAttributes` | Copies our `ALPC_PORT_ATTRIBUTES` from user-mode into the kernel object. Validates `MaxMessageLength`, `SecurityQos`, flags |
| 5 | `nt!AlpcpSetOwnerProcessPort` | Writes `_ALPC_PORT.OwnerProcess = current EPROCESS` — stamps our server as the owner |
| 6 | `nt!AlpcpAllocateBlob` | Allocates an ALPC blob (internal tracking structure for message data and resources) |
| 7 | `nt!AlpcInitializeHandleTable` | Sets up the handle table for this port — used when ALPC messages carry handles between processes |
| 8 | `nt!ObInsertObjectEx` | **THE BIG ONE** — registers the `_ALPC_PORT` in the Object Manager under `\RPC Control\ALPC_Reverrsing_Port`. After this, clients can find and connect. Returns a HANDLE to our server process |
| 9 | `nt!_security_check_cookie` | Compiler-generated stack canary check (/GS security) |
| 10 | `nt!ObfDereferenceObject` (×2) | Decrements reference count on kernel objects — cleanup to balance references taken during creation |

---

## Step 6: The Created Port Object in the Kernel

After `AlpcpCreateConnectionPort` returned, we broke at `nt!NtAlpcCreatePort+0x29` and used `!object` to look up our port in the kernel namespace:

![!object showing the live ALPC port at ffffa784a1f9ae00](image-6.png)

**What it tells us:**

| Field | Value | Meaning |
|-------|-------|---------|
| Object | `ffffa784a1f9ae00` | Kernel address of the `_ALPC_PORT` |
| Type | `ALPC Port` | Object Manager type |
| HandleCount | 1 | One user-mode handle (our server) |
| PointerCount | 2 | Two kernel references |
| Name | `ALPC_Reverrsing_Port` | Registered in `\RPC Control\` directory |

The port is now a first-class kernel object. Any process that knows the name can attempt to connect.

---

## Step 7: Full Structure Dump of _ALPC_PORT

We ran `dt nt!_ALPC_PORT ffffa784a1f9ae00` to see every field inside the port object:

![dt nt!_ALPC_PORT — full internal structure of the connection port](image-7.png)

**Key fields and what they mean:**

| Offset | Field | Value | Significance |
|--------|-------|-------|-------------|
| +0x000 | PortListEntry | linked list | Links ALL ALPC ports system-wide |
| +0x010 | CommunicationInfo | `bcb09580` | `_ALPC_COMMUNICATION_INFO` — will link server/client comm ports during connect |
| +0x018 | OwnerProcess | `9d3020c0` | → `_EPROCESS` of ALPC_Server.exe (verified below) |
| +0x040 | StaticSecurity | present | Security token snapshot for client impersonation |
| +0x088 | MainQueue | → self | **EMPTY** (circular list head pointing to itself) |
| +0x098 | LargeMessageQueue | → self | **EMPTY** |
| +0x0b0 | PendingQueue | → self | **EMPTY** |
| +0x0c8 | DirectQueue | → self | **EMPTY** |
| +0x0d8 | Semaphore | `9b8690c8` | `_KSEMAPHORE` — signaled when messages arrive, wakes blocking `NtAlpcSendWaitReceivePort` |
| +0x0e8 | PortAttributes | present | Our attributes (MaxMessageLength, QoS, flags) |
| +0x1a8 | TargetQueuePort | `(null)` | **No client connected yet** |
| +0x1b0 | TargetSequencePort | `(null)` | **No active connection** |
| +0x1c0–1d4 | All queue lengths | `0` | All five queues are empty |

**All 5 queues empty, TargetQueuePort null, no client yet** — the port is freshly created and waiting for connections.

---

## Step 8: Verifying the Owner Process

We confirmed the OwnerProcess pointer links back to our server:

![dt nt!_EPROCESS confirming OwnerProcess = ALPC_Server.exe PID 0x1620](image-8.png)

```
dt nt!_EPROCESS ffffa7849d3020c0 ImageFileName UniqueProcessId
   +0x440 UniqueProcessId : 0x00000000`00001620
   +0x5a8 ImageFileName   : [15] "ALPC_Server.ex"
```

**Confirmed:** The port's OwnerProcess is PID `0x1620` = `ALPC_Server.exe`.

---

## Complete Picture: server.c Line 209 → Kernel Object

```
server.c:209                                     Kernel Pool Memory
────────────                                     ──────────────────

g_NtAlpcCreatePort(                              _ALPC_PORT @ ffffa784a1f9ae00
  &serverPort,     ──────────────────────────►     │
  &objAttr,          ntdll stub → syscall           ├─ OwnerProcess = ALPC_Server.exe (PID 0x1620)
  &portAttr)           → NtAlpcCreatePort           ├─ 5 Message Queues (all empty)
                         → enter critical region    ├─ Semaphore (for blocking receive)
                         → AlpcpCreateConnectionPort├─ PortAttributes (our flags/QoS)
                           → memset                 ├─ HandleTable (for handle passing)
                           → AlpcpCreatePort        ├─ CommunicationInfo (for future connections)
                           → AlpcpInitializePort    ├─ StaticSecurity (impersonation context)
                           → ValidateAndSetPortAttr │
                           → SetOwnerProcessPort    Named: "\RPC Control\ALPC_Reverrsing_Port"
                           → AlpcpAllocateBlob      Registered in Object Manager
                           → AlpcInitHandleTable    HandleCount: 1 | PointerCount: 2
                           → ObInsertObjectEx ────► visible to entire system
                         → leave critical region
                                                    
serverPort = HANDLE  ◄──────────────────────────  handle returned to user-mode
(stored in our variable)                         
```

Every step above was **observed live** in the kernel debugger — not read from documentation or assumed.
