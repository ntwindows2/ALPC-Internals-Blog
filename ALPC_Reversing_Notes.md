# ALPC Reversing — Practical Lab Notes

> **What this is:** Step-by-step notes from our hands-on reversing session.  
> **Setup:** VM connected to WinDbg kernel debugger. IDA/Ghidra for static analysis. Our custom ALPC server + client code for testing.  
> **Goal:** Trace what actually happens under the hood when our code calls ALPC functions.

---

## Lab Session 1: What Happens When We Call NtAlpcCreatePort?

Our `server.c` calls `g_NtAlpcCreatePort(&serverPort, &objAttr, &portAttr)`.  
That function pointer points to `ntdll!NtAlpcCreatePort`. Let's see what it actually does.

### 1.1 — Opened ntdll.dll in IDA, jumped to NtAlpcCreatePort

![NtAlpcCreatePort IDA Decompilation](screenshots/NtAlpcCreatePort_ntdll.png)

IDA shows this decompilation:

![alt text](image.png)

**What we found:** This function does absolutely nothing interesting in user-mode. It's just a stub. Let's break it apart.

### 1.2 — `result = 123` → This Is the Syscall Number

IDA is showing `result = 123` which is `0x7B` in hex. This is the **System Service Number (SSN)** — an index into the kernel's SSDT (System Service Descriptor Table).

When we fire `syscall`, the CPU switches to Ring 0 and the kernel reads EAX to figure out which kernel function to call: `SSDT[0x7B]` → `nt!NtAlpcCreatePort`.

> **Important:** This number (123) is specific to **our** Windows build. Different Windows versions have different SSNs. That's why Microsoft says "don't call these directly."

### 1.3 — `MEMORY[0x7FFE0308]` → KUSER_SHARED_DATA Check

This address is inside **KUSER_SHARED_DATA**, a structure the kernel maps at fixed address `0x7FFE0000` in every process:

```
0x7FFE0000 + 0x308 = 0x7FFE0308 → SystemCall field
```

It checks if the CPU supports the fast `syscall` instruction or needs the old `int 2Eh` interrupt gate:

| Check | Path Taken | When |
|-------|-----------|------|
| bit is set | `int 2Eh` | Ancient CPUs only |
| bit is clear | `syscall` | Every modern x64 system |

**On our VM:** It takes the `syscall` path. Always will on x64.

### 1.4 — So What Actually Happens When Our Server Calls This?

```
Our server.c                          ntdll.dll                         Kernel
───────────                           ─────────                         ──────

g_NtAlpcCreatePort(                   NtAlpcCreatePort():
  &serverPort,  ← RCX                   MOV EAX, 0x7B
  &objAttr,     ← RDX                   SYSCALL ──────────────────────► nt!NtAlpcCreatePort
  &portAttr     ← R8                                                      │
)                                                                          ▼
                                                                    [does real work here]
                                                                           │
                                      returns NTSTATUS ◄────────────── SYSRET
                                      in RAX
```

**Bottom line from IDA:** `ntdll!NtAlpcCreatePort` is a ~6 instruction trampoline. Zero logic. All it does is put 123 in EAX and syscall into the kernel. The real reversing starts on the kernel side.

---

## Lab Session 2: Resolving the Syscall via SSDT in WinDbg

We know from IDA that `NtAlpcCreatePort` uses syscall number `0x7B` (123). Now let's **prove** which kernel function the SSDT maps it to using our live kernel debugger.

### 2.1 — Reading the SSDT Entry for Syscall 0x7B

![SSDT Resolution in WinDbg](image-1.png)

```
6: kd> dd /c1 kiservicetable+4*0x7B L1
fffff806`0eee538c  06542000
```

**What we did:** We read 1 DWORD (`L1`) from the SSDT at index `0x7B`.

**Breaking it down:**
- `kiservicetable` → base address of the SSDT (System Service Descriptor Table) in the kernel
- `+4*0x7B` → each SSDT entry is 4 bytes, so we jump to entry number 0x7B (123)
- Address `fffff806'0eee538c` → this is where SSDT entry #0x7B lives in kernel memory
- Value `06542000` → this is the **encoded offset** to the kernel function

> **How SSDT encoding works:** The SSDT doesn't store raw function pointers. Instead it stores a **relative offset** that is right-shifted by 4 bits. To decode: take the value and arithmetic-right-shift by 4 (`>>>4`), then add it to `kiservicetable` base.

### 2.2 — Decoding the SSDT Offset → Kernel Function

```
6: kd> u kiservicetable + (06542000>>>4) L1
nt!NtAlpcCreatePort:
fffff806`0f5393a0 4053    push  rbx
```

**What we did:** We decoded the SSDT entry and asked WinDbg to **unassemble** (`u`) the function at that address.

**Result:**
| Field | Value |
|-------|-------|
| **Kernel function** | `nt!NtAlpcCreatePort` |
| **Address** | `fffff806'0f5393a0` |
| **First instruction** | `push rbx` (standard function prologue) |

### 2.3 — The Full Syscall Resolution Chain (Proven)

```
ntdll!NtAlpcCreatePort                                                    
  │  MOV EAX, 0x7B                                                       
  │  SYSCALL                                                              
  ▼                                                                       
KiSystemCall64 (kernel entry point)                                       
  │  Reads EAX = 0x7B                                                    
  │  Looks up SSDT:                                                       
  │    kiservicetable + 4*0x7B → address fffff806`0eee538c               
  │    Value at that address   → 06542000 (encoded offset)                
  │    Decode: kiservicetable + (06542000 >>> 4)                          
  ▼                                                                       
nt!NtAlpcCreatePort @ fffff806`0f5393a0                                   
  │  push rbx          ← we land HERE                                    
  │  ...               ← real kernel logic begins                        
  ▼                                                                       
```

**Confirmed:** Syscall `0x7B` dispatches to `nt!NtAlpcCreatePort` on our Windows build.

---

## Lab Session 3: Breakpoint Hit — Inside nt!NtAlpcCreatePort

We set `bp nt!NtAlpcCreatePort`, ran our server, and it broke. First we checked the **call stack**:

### 3.1 — Call Stack (`k`) — Proving the Full Path

![Call Stack at NtAlpcCreatePort](image-2.png)

```
2: kd> k
 # Child-SP          RetAddr               Call Site
00 ffff8188`572ef458  fffff806`0f241408     nt!NtAlpcCreatePort              ← WE ARE HERE
01 ffff8188`572ef460  00007ff9`00d70ef4     nt!KiSystemServiceCopyEnd+0x28   ← syscall dispatcher
02 00000008`5477f7e8  0007ff6`ba3f15be      ntdll!NtAlpcCreatePort+0x14      ← ntdll stub
03 00000008`5477f7f0  0007ff9`00cd0000      ALPC_Server!main+0x20e [server.c @ 209]  ← OUR CODE
04 00000008`5477f7f8  0007ff6`ba3f3498      ntdll!LdrpGetModuleName <PERF>
05 00000008`5477f800  00000000`000000e8     ALPC_Server!'string'
```

**What this proves:** We can trace the exact path:
```
Our server.c line 209 → ntdll!NtAlpcCreatePort (syscall stub) → kernel syscall dispatcher → nt!NtAlpcCreatePort
```

### 3.2 — Disassembly of nt!NtAlpcCreatePort (`uf`)

![Disassembly of nt!NtAlpcCreatePort](image-3.png)

```asm
2: kd> uf nt!NtAlpcCreatePort
nt!NtAlpcCreatePort:
fffff806`0f5393a0  push    rbx
fffff806`0f5393a2  sub     rsp,30h
fffff806`0f5393a6  mov     rax,qword ptr gs:[188h]    ; get current KTHREAD
fffff806`0f5393af  xor     r9d,r9d                    ; r9 = 0
fffff806`0f5393b2  mov     byte ptr [rsp+28h],0       ; local var = 0
fffff806`0f5393b7  mov     byte ptr [rsp+20h],0       ; local var = 0
fffff806`0f5393bc  dec     word ptr [rax+1E4h]        ; KTHREAD.KernelApcDisable--
fffff806`0f5393c3  nop
fffff806`0f5393c4  call    nt!AlpcpCreateConnectionPort (fffff806`0f5393e8)   ← THE REAL FUNCTION
fffff806`0f5393c9  mov     rcx,qword ptr gs:[188h]    ; get KTHREAD again
fffff806`0f5393d2  mov     ebx,eax                    ; save return NTSTATUS
fffff806`0f5393d4  call    nt!KeLeaveCriticalRegionThread (fffff806`0f0d4540)  ; re-enable APCs
fffff806`0f5393d9  mov     eax,ebx                    ; restore NTSTATUS
fffff806`0f5393db  add     rsp,30h
fffff806`0f5393df  pop     rbx
fffff806`0f5393e0  ret
```

### 3.3 — What We Found

`nt!NtAlpcCreatePort` is **another thin wrapper!** It only does 3 things:

1. **Enters a Critical Region** — `dec word ptr [rax+1E4h]` decrements `KTHREAD.KernelApcDisable` to prevent APCs (Asynchronous Procedure Calls) from interrupting the operation. This ensures the port creation is atomic — no APC can fire in the middle of it.

2. **Calls `AlpcpCreateConnectionPort`** — This is where all the real work happens. The `p` prefix in `Alpcp` means it's a **private/internal** function. This is the function that actually allocates the `_ALPC_PORT` kernel object.

3. **Leaves the Critical Region** — Calls `KeLeaveCriticalRegionThread` to re-enable APCs, then returns the NTSTATUS from `AlpcpCreateConnectionPort`.

```
nt!NtAlpcCreatePort
  │
  ├─ Enter Critical Region (disable APCs)
  │     dec KTHREAD.KernelApcDisable
  │
  ├─ call AlpcpCreateConnectionPort(...)    ← ALL the real work
  │     returns NTSTATUS in EAX
  │
  ├─ Leave Critical Region (re-enable APCs)
  │     call KeLeaveCriticalRegionThread
  │
  └─ return NTSTATUS
```

> **Key insight:** We need to go **one level deeper** — into `AlpcpCreateConnectionPort` at `fffff806'0f5393e8` — that's where the ALPC port object gets created, initialized, and registered.

---

## Lab Session 4: Inside AlpcpCreateConnectionPort — The Real Work

We set `bp nt!AlpcpCreateConnectionPort`, hit it, and ran `uf /c` to list every function it calls.

### 4.1 — Call Stack Confirms We're One Level Deeper

![Call Stack at AlpcpCreateConnectionPort](image-4.png)

```
#00  nt!AlpcpCreateConnectionPort           ← WE ARE HERE NOW
#01  nt!NtAlpcCreatePort+0x29              ← called us
#02  nt!KiSystemServiceCopyEnd+0x28
#03  ntdll!NtAlpcCreatePort+0x14
#04  ALPC_Server!main+0x20e [server.c @ 209]
```

### 4.2 — All Functions Called by AlpcpCreateConnectionPort (`uf /c`)

![uf /c AlpcpCreateConnectionPort](image-5.png)

```
2: kd> uf /c nt!AlpcpCreateConnectionPort

nt!AlpcpCreateConnectionPort (fffff806`0f5393e8):
  +0x3c   call nt!memset                              (fffff806`0f242dc0)
  +0xd3   call nt!AlpcpCreatePort                     (fffff806`0f5a06c0)
  +0x116  call nt!AlpcpInitializePort                 (fffff806`0f59fbe8)
  +0x15d  call nt!AlpcpValidateAndSetPortAttributes   (fffff806`0f59f984)
  +0x17e  call nt!AlpcpSetOwnerProcessPort            (fffff806`0f59f92c)
  +0x192  call nt!AlpcpAllocateBlob                   (fffff806`0f5e4ee0)
  +0x1d6  call nt!AlpcInitializeHandleTable           (fffff806`0f5a066c)
  +0x205  call nt!ObInsertObjectEx                    (fffff806`0f5d4b50)
  +0x235  call nt!_security_check_cookie              (fffff806`0f1e8420)
  +0x1b563c call nt!ObfDereferenceObject              (fffff806`0f6eea24)
  +0x1b655  call nt!ObfDereferenceObject              (fffff806`0f15d8d0)
```

### 4.3 — What Each Call Does (Step by Step)

This is the **complete recipe** for creating an ALPC port in the kernel. Here's what each function does in order:

```
AlpcpCreateConnectionPort
  │
  │  ① nt!memset
  │     → Zeros out a local buffer/structure on the stack
  │     → Clean slate before filling in port data
  │
  │  ② nt!AlpcpCreatePort
  │     → Calls ObCreateObjectEx internally
  │     → Allocates a new _ALPC_PORT kernel object in pool memory
  │     → Object type = "ALPC Port" (AlpcPortObjectType)
  │     → This is where kernel memory is actually allocated for our port
  │
  │  ③ nt!AlpcpInitializePort
  │     → Sets up the internals of the _ALPC_PORT:
  │        - Initializes the 5 message queues (Main, Pending, Large, Canceled, Direct)
  │        - Sets port state/type to "Connection Port"
  │        - Initializes locks (IncomingQueueLock, etc.)
  │        - Sets up the linked list entries
  │
  │  ④ nt!AlpcpValidateAndSetPortAttributes
  │     → Copies our ALPC_PORT_ATTRIBUTES from user-mode into the kernel object
  │     → Validates what we passed from server.c:
  │        - MaxMessageLength = sizeof(MY_ALPC_MESSAGE) = 296 bytes
  │        - SecurityQos.ImpersonationLevel = SecurityAnonymous
  │        - Flags = ALPC_PORFLG_NONE (0x0)
  │     → Stores them at _ALPC_PORT + 0x100
  │
  │  ⑤ nt!AlpcpSetOwnerProcessPort
  │     → Sets _ALPC_PORT.OwnerProcess = current EPROCESS (our server.exe)
  │     → This is how the kernel knows which process owns this port
  │
  │  ⑥ nt!AlpcpAllocateBlob
  │     → Allocates an ALPC blob (internal tracking structure)
  │     → Used by the kernel to track message data and resources
  │
  │  ⑦ nt!AlpcInitializeHandleTable
  │     → Sets up the handle table for this port
  │     → Used to track handles passed through ALPC message attributes
  │       (e.g., when passing file handles between processes)
  │
  │  ⑧ nt!ObInsertObjectEx
  │     → THE BIG ONE — registers the _ALPC_PORT in the Object Manager
  │     → Makes "\RPC Control\ALPC_Reverrsing_Port" visible system-wide
  │     → Returns a HANDLE back to our server.exe (this becomes serverPort)
  │     → After this call, clients can find and connect to our port
  │
  │  ⑨ nt!_security_check_cookie
  │     → Stack canary check (compiler-generated security — /GS flag)
  │     → Verifies the stack wasn't corrupted during execution
  │
  │  ⑩ nt!ObfDereferenceObject (×2)
  │     → Decrements reference count on kernel objects
  │     → Cleanup — balances references taken during creation
  │
  └─ Returns NTSTATUS to NtAlpcCreatePort → returns to our server.c
```

### 4.4 — Visual: From Our Code to Kernel Object

```
server.c line 209                                        Kernel Memory
─────────────────                                        ─────────────

g_NtAlpcCreatePort(                                      
  &serverPort,       ─────────────────────────────────►  _ALPC_PORT object
  &objAttr,            syscall → NtAlpcCreatePort          │
  &portAttr)             → AlpcpCreateConnectionPort       ├─ OwnerProcess = server.exe
                            → AlpcpCreatePort              ├─ PortAttributes (our flags/QoS)
                            → AlpcpInitializePort          ├─ Message Queues (5 empty queues)
                            → ValidateAndSetPortAttr       ├─ HandleTable (initialized)
                            → SetOwnerProcessPort          ├─ Type = ConnectionPort
                            → AlpcpAllocateBlob            │
                            → AlpcInitializeHandleTable    Named: "\RPC Control\ALPC_Reverrsing_Port"
                            → ObInsertObjectEx ──────────► Registered in Object Manager
                                                           │
serverPort = HANDLE ◄──────────────────────────────────────┘
```

---

## Lab Session 5: Dumping the Live ALPC Port Object

After `AlpcpCreateConnectionPort` returned, we broke at `nt!NtAlpcCreatePort+0x29` and used `!object` to find our port in the kernel namespace.

### 5.1 — Breakpoint after creation + !object lookup

```
nt!NtAlpcCreatePort+0x29:
fffff806`0f5393c9 65488b0c2588010000 mov rcx,qword ptr gs:[188h]

2: kd> !object \RPC Control\ALPC_Reverrsing_Port
Object: ffffa784a1f9ae00   Type: (ffffa7849b8fb0c0) ALPC Port
    ObjectHeader: ffffa784a1f9add0 (new version)
    HandleCount: 1   PointerCount: 2
    Directory Object: ffffd0084b3f8fa20   Name: ALPC_Reverrsing_Port
```

![!object dump of ALPC_Reverrsing_Port](image-6.png)

### 5.2 — What the output tells us

| Field | Value | Meaning |
|-------|-------|---------|
| Object | `ffffa784a1f9ae00` | Kernel address of the `_ALPC_PORT` structure |
| Type | `ALPC Port` | Object Manager type for ALPC ports |
| ObjectHeader | `ffffa784a1f9add0` | `_OBJECT_HEADER` at body − 0x30 (standard header size) |
| HandleCount | 1 | One user-mode handle (our server process owns it) |
| PointerCount | 2 | Two kernel references (from ObInsertObjectEx) |
| Directory | `ffffd0084b3f8fa20` | The `\RPC Control` directory where the port lives |
| Name | `ALPC_Reverrsing_Port` | Port name registered by our server code |

**Key takeaway:** The port is now a first-class kernel object sitting in the Object Manager namespace. Any process that knows the name `\RPC Control\ALPC_Reverrsing_Port` can attempt to connect.

### 5.3 — Dumped the full _ALPC_PORT structure

```
2: kd> dt nt!_ALPC_PORT ffffa784a1f9ae00
   +0x000 PortListEntry        : _LIST_ENTRY [0xffffa784`0fa56270 - 0xffffa784`9cd3f240]
   +0x010 CommunicationInfo    : 0xffffa784`bcb09580 _ALPC_COMMUNICATION_INFO
   +0x018 OwnerProcess         : 0xffffa784`9d3020c0 _EPROCESS
   +0x020 CompletionPort       : (null)
   +0x028 CompletionKey        : (null)
   +0x030 CompletionPacketLookaside : (null)
   +0x038 PortContext           : (null)
   +0x040 StaticSecurity       : _SECURITY_CLIENT_CONTEXT
   +0x080 IncomingQueueLock    : _EX_PUSH_LOCK
   +0x088 MainQueue            : _LIST_ENTRY [self→self]  ← EMPTY
   +0x098 LargeMessageQueue    : _LIST_ENTRY [self→self]  ← EMPTY
   +0x0a8 PendingQueueLock     : _EX_PUSH_LOCK
   +0x0b0 PendingQueue         : _LIST_ENTRY [self→self]  ← EMPTY
   +0x0c0 DirectQueueLock      : _EX_PUSH_LOCK
   +0x0c8 DirectQueue          : _LIST_ENTRY [self→self]  ← EMPTY
   +0x0d8 Semaphore            : 0xffffa784`9b8690c8 _KSEMAPHORE
   +0x0e0 DummyEvent           : _KEVENT
   +0x0e8 PortAttributes       : _ALPC_PORT_ATTRIBUTES
   +0x148 CompletionList       : (null)
   +0x170 CallbackObject       : (null)
   +0x178 CallbackContext      : (null)
   +0x180 CancelQueue          : _LIST_ENTRY
   +0x194 ReferenceNo          : 0
   +0x198 ReferenceNoWait      : (null)
   +0x1a8 TargetQueuePort      : (null)   ← NO CLIENT YET
   +0x1b0 TargetSequencePort   : (null)   ← NO CONNECTION
   +0x1b8 CachedMessage        : (null)
   +0x1c0 MainQueueLength      : 0
   +0x1c4 LargeMessageQueueLength : 0
   +0x1c8 PendingQueueLength   : 0
   +0x1cc DirectQueueLength    : 0
   +0x1d0 CancelQueueLength    : 0
   +0x1d4 WaitQueueLength      : 0
```

![dt nt!_ALPC_PORT dump](image-7.png)

**Key observations:**

1. **All 5 queues empty** — every `_LIST_ENTRY` points to itself (circular list head = empty). No messages, no client yet.
2. **OwnerProcess** = `9d3020c0` — our `ALPC_Server.exe` EPROCESS (confirmed by `!findhandle` earlier).
3. **CommunicationInfo** at `bcb09580` — this `_ALPC_COMMUNICATION_INFO` struct will link the server connection port to the client/server comm port pair once a client connects.
4. **Semaphore** at `9b8690c8` — when our `ReceiveThread` calls `NtAlpcSendWaitReceivePort` to block-wait, it waits on **this kernel semaphore**. A client message signals it.
5. **TargetQueuePort = null** — confirms no client has connected to this port yet.
6. **CompletionPort = null** — we're using blocking receive, not I/O completion ports.

---

## Next Steps

- [x] ~~Set `bp nt!NtAlpcCreatePort` in WinDbg, resolve syscall via SSDT~~
- [x] ~~Disassemble `nt!NtAlpcCreatePort` → found it calls `AlpcpCreateConnectionPort`~~
- [x] ~~List all calls inside `AlpcpCreateConnectionPort` — found the full creation chain~~
- [x] ~~`!object` lookup to find the live port at `ffffa784a1f9ae00`~~
- [x] ~~`dt nt!_ALPC_PORT` — dumped full structure, all queues empty, no client yet~~
- [x] ~~Trace `NtAlpcConnectPort` — breakpoint hit from ALPC_Client.exe~~
- [x] ~~`uf /c AlpcpCreateClientPort` — full client port creation chain (20+ calls)~~
- [x] ~~`uf /c AlpcpProcessConnectionRequest` — connection handshake internals~~
- [ ] Trace `NtAlpcSendWaitReceivePort` to see the double-buffer message copy

---

## Lab Session 6: Tracing NtAlpcConnectPort — Client Connection

We set `bp nt!NtAlpcConnectPort`, ran `ALPC_Client.exe`, and the breakpoint fired.

### 6.1 — Call Stack Confirms Client Context

![Call stack at NtAlpcConnectPort — from ALPC_Client!main](image-9.png)

```
#00  nt!NtAlpcConnectPort                  ← WE ARE HERE
#01  nt!KiSystemServiceCopyEnd+0x28
#02  ntdll!NtAlpcConnectPort+0x14
#03  ALPC_Client!main+0x2c4 [client.c @ 158]
```

### 6.2 — uf /c nt!NtAlpcConnectPort — Another Thin Wrapper

![uf + uf/c showing NtAlpcConnectPort is a wrapper around AlpcpConnectPort](image-10.png)

Just like `NtAlpcCreatePort`, this function is a **parameter-shuffling wrapper**. No critical region this time — it copies all 11 parameters from user-mode stack into kernel stack frame, then:

```
call nt!AlpcpConnectPort
ret
```

### 6.3 — uf /c nt!AlpcpConnectPort — The Real Connect Function

![uf /c AlpcpConnectPort — all internal calls](image-11.png)

```
AlpcpConnectPort calls:
  ① memset                           → zero local buffers
  ② SeCaptureSecurityDescriptor      → capture security desc from user-mode
  ③ SeCaptureSid                     → capture SID (we passed NULL = any server)
  ④ AlpcpCreateClientPort            → CREATE the client comm port ← KEY
  ⑤ AlpcpProcessConnectionRequest    → HANDSHAKE with server      ← KEY
  ⑥ ObfDereferenceObject             → cleanup
  ⑦ SeReleaseSecurityDescriptor      → free captured security desc
  ⑧ KeLeaveCriticalRegionThread      → re-enable APCs
  ⑨ _security_check_cookie           → stack canary
  ⑩ SeReleaseSid                     → free captured SID
  ⑪ NtClose                          → error path only — close partial handle
```

### 6.4 — Deep Dive: AlpcpCreateClientPort (20+ calls)

This is how the kernel builds the client-side communication port:

```
AlpcpCreateClientPort
  │
  │  ① ObReferenceObjectByName
  │     → Looks up "\RPC Control\ALPC_Reverrsing_Port" in Object Manager
  │     → FINDS the server's connection port, refs it
  │
  │  ② ExAcquirePushLockSharedEx
  │     → Shared lock on connection port (multiple clients can connect)
  │
  │  ③ ObfReferenceObjectWithTag
  │     → Tagged reference for debugging — who holds refs on the port
  │
  │  ④ AlpcpCheckConnectionSecurity
  │     → SECURITY GATE — checks client's token against port's security
  │     → If denied, connection fails here
  │
  │  ⑤ AlpcpCreatePort
  │     → Allocates a NEW _ALPC_PORT in pool (ObCreateObjectEx internally)
  │     → This is the CLIENT communication port
  │
  │  ⑥ AlpcpInitializePort
  │     → Initializes queues, semaphore, locks — same as server side
  │     → Port type = "Client Communication Port"
  │
  │  ⑦ AlpcpAllocateBlob
  │     → Internal tracking blob
  │
  │  ⑧ ExAcquirePushLockExclusiveEx (×2)
  │     → EXCLUSIVE locks — modifying shared state
  │     → Linking client port to server's connection port
  │
  │  ⑨ AlpcInitializeHandleTable
  │     → Handle table for passing handles through ALPC messages
  │
  │  ⑩ AlpcpValidateAndSetPortAttributes
  │     → Copies client's attributes into kernel port
  │
  │  ⑪ AlpcpAllocateMessage
  │     → Allocates kernel message buffer for connect payload
  │     → "CONNECT from pid=..." goes here
  │
  │  ⑫ AlpcpSetOwnerProcessPort
  │     → Sets OwnerProcess = ALPC_Client.exe
  │
  │  ⑬ ObInsertObjectEx
  │     → Registers client comm port → returns HANDLE (becomes commPort)
  │
  │  ⑭ SeCreateClientSecurity
  │     → Creates security context — server can impersonate this client
  │
  │  ⑮ Cleanup: release locks, deref objects
  │
  └─ Returns client comm port
```

### 6.5 — Deep Dive: AlpcpProcessConnectionRequest (the handshake)

```
AlpcpProcessConnectionRequest
  │
  │  ① memset                              → zero buffers
  │
  │  ② AlpcpProbeForWriteMessageHeader     → probe user-mode buffer is writable
  │  ③ AlpcpProbeAndCaptureMessageHeader   → safely copy PORT_MESSAGE from user-mode
  │  ④ AlpcpProbeMessageAttributes         → validate message attributes
  │     → Kernel NEVER trusts user-mode pointers — must probe+capture
  │
  │  ⑤ AlpcpFormatConnectionRequest        → builds LPC_CONNECTION_REQUEST message
  │     → Wraps our "CONNECT from pid=..." payload
  │     → Sets MessageType = LPC_CONNECTION_REQUEST
  │
  │  ⑥ AlpcpDispatchConnectionRequest      ← DELIVERY
  │     → Enqueues request on the SERVER's MainQueue
  │     → Signals server's Semaphore
  │     → Server's ReceiveThread WAKES UP
  │
  │  ⑦ AlpcpReceiveSynchronousReply        ← CLIENT BLOCKS
  │     → Client thread SLEEPS waiting for server to accept/reject
  │     → Server sees LPC_CONNECTION_REQUEST → calls NtAlpcAcceptConnectPort
  │     → Kernel creates SERVER comm port, links both ports
  │     → Wakes this thread with STATUS_SUCCESS
  │
  │  ⑧ AlpcpExposeAttributes               → expose attrs back to client
  │  ⑨ AlpcpReadMessageData                → read server's accept reply
  │
  │  Logging (debug/ETW):
  │     AlpcpLogConnectRequest / ConnectFail / ConnectSuccess
  │
  └─ Returns NTSTATUS
```

### 6.6 — Connection Timeline

```
BEFORE:  1 port  (server's connection port)

DURING:
  Client                    Kernel                         Server
  ──────                    ──────                         ──────
  NtAlpcConnectPort()
    → AlpcpCreateClientPort
      → ObReferenceObjectByName ► finds server port
      → AlpcpCheckConnectionSecurity ► access check
      → AlpcpCreatePort ──────► client comm port (#2)
      → ObInsertObjectEx ─────► client gets HANDLE
    → AlpcpProcessConnectionRequest
      → AlpcpFormatConnectionRequest
      → AlpcpDispatchConnectionRequest ► enqueue on server
                                         signal semaphore
                                                            ReceiveThread wakes!
      → AlpcpReceiveSynchronousReply     sees LPC_CONNECTION_REQUEST
         (CLIENT SLEEPS)                                    NtAlpcAcceptConnectPort
                                          creates server comm port (#3)
                                          links #2 ↔ #3
         (CLIENT WAKES) ◄────────────── accept signal
      ← STATUS_SUCCESS

AFTER:  3 ports
  #1  Connection Port   (server — accepts new clients)
  #2  Client Comm Port  (client — owned by ALPC_Client.exe)
  #3  Server Comm Port  (server — owned by ALPC_Server.exe)
      #2 ↔ #3 are linked for bidirectional communication
```

---

## Next Steps

- [x] ~~Set `bp nt!NtAlpcCreatePort` in WinDbg, resolve syscall via SSDT~~
- [x] ~~Disassemble `nt!NtAlpcCreatePort` → found it calls `AlpcpCreateConnectionPort`~~
- [x] ~~List all calls inside `AlpcpCreateConnectionPort` — found the full creation chain~~
- [x] ~~`!object` lookup to find the live port at `ffffa784a1f9ae00`~~
- [x] ~~`dt nt!_ALPC_PORT` — dumped full structure, all queues empty, no client yet~~
- [x] ~~Trace `NtAlpcConnectPort` — full client connection chain documented~~
- [x] ~~`AlpcpAcceptConnectPort` — server-side accept, port triangle proven~~
- [x] ~~`_ALPC_COMMUNICATION_INFO` — shared pairing structure, CommunicationsList tracking~~
- [x] ~~TargetQueuePort asymmetry — client→Connection Port (multiplexed), server→Client Comm (direct)~~
- [x] ~~Trace `NtAlpcSendWaitReceivePort` — double-buffer copy, PendingQueue lifecycle, orphaned messages~~

---

## Lab Session 7: Tracing NtAlpcSendWaitReceivePort — Message Flow

Full details in **`NtAlpcSendWaitReceivePort_Internals.md`**. Key findings below.

### 7.1 — NtAlpcSendWaitReceivePort Handles Both Send and Receive

Single syscall, two paths:
- `SendMsg != NULL` → calls `AlpcpSendMessage`
- `RecvMsg != NULL` → calls `AlpcpReceiveMessage`

Server's ReceiveThread hits it first (blocking wait), then client's SendThread hits it to send.

### 7.2 — The Send Path: AlpcpCaptureMessageData (First Copy)

```
AlpcpSendMessage
  → AlpcpDispatchNewMessage
    → AlpcpCompleteDispatchMessage
      → AlpcpCaptureMessageDataSafe
        → AlpcpCaptureMessageData (3× memcpy)
```

Three `memcpy` calls: PORT_MESSAGE header, payload data, extra data. Allocates a `_KALPC_MESSAGE` blob in kernel pool via `ExAllocatePool2`.

**Proof — kernel blob contains our string:**
```
da ffffd084b601cca0+0f0+28
"Hello from client! message #1 (async)"
```

### 7.3 — Direct Delivery Optimization

After send, MainQueueLength = 0 and PendingQueueLength = 1. The message **skipped MainQueue** because the server thread was already waiting in WaitQueue. Kernel delivered directly to the waiting thread.

### 7.4 — Walking All 5 Messages in PendingQueue

Client sent 5 fire-and-forget messages. All 5 stored as `_KALPC_MESSAGE` blobs in Connection Port's PendingQueue:

| # | Kernel Address | Payload |
|---|---------------|---------|
| 1 | `ffffd084b601cca0` | `"Hello from client! message #1 (async)"` |
| 2 | `ffffd084b91449d0` | `"Hello from client! message #2 (async)"` |
| 3 | `ffffd084bca5eca0` | `"Hello from client! message #3 (async)"` |
| 4 | `ffffd084ba0f8b60` | `"Hello from client! message #4 (async)"` |
| 5 | `ffffd084b6785c60` | `"Hello from client! message #5 (async)"` |

### 7.5 — The Receive Path: AlpcpReadMessageData (Second Copy)

```
AlpcpReceiveMessage
  → ProbeForWrite (validate server buffer)
  → AlpcpReceiveMessagePort (dequeue)
  → AlpcpReadMessageData (2× memcpy: header + payload)
  → AlpcpUnlockBlob (release reference)
```

Server printed all 5 messages in its console — second copy proven.

### 7.6 — Orphaned Messages: Copy ≠ Free

After server read all 5 AND client terminated, PendingQueueLength was **still 5**. Key discoveries:

- `AlpcpReadMessageData` copies to server but does NOT free the blob
- Blobs stay in PendingQueue waiting for a reply that never comes (fire-and-forget)
- Client exit NULLs OwnerPort on all blobs (prevents use-after-free)
- CommunicationInfo structures completely freed (Memory read error)
- Client Comm Port address recycled to svchost.exe (pool memory reuse)
- Blobs only freed when server exits and Connection Port is destroyed

### 7.7 — Why Fire-and-Forget Leaks

```
Normal:  Client sends → Server replies → PendingQueue drained (0)
Ours:    Client sends → Server reads (no reply) → PendingQueue stays (5)
         → Only cleaned on Connection Port destruction (server exit)
```

---

*All three ALPC syscalls fully traced: NtAlpcCreatePort, NtAlpcConnectPort, NtAlpcSendWaitReceivePort.*
