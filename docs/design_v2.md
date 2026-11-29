# DEFw v2 Design Proposal

**Status:** implemented. DEFw v2 replaced v1 in November 2026, and v1's
runtime was removed from this repository. Its last commit is `8a3b94f`.
This document is kept as the design's record, so it speaks of v1 and of
the two versions side by side as they were when it was written.
**Owner:** Doug Oucharek
**Date:** 4 September 2026

## Executive Summary

DEFw v1 puts its application layer in Python. The C runtime owns processes,
sockets and the fabric, while the remote-object model, the directory service,
method dispatch and the wire format all live in an embedded interpreter. Two
consequences now block work. A C program cannot join DEFw at all, which is why
the Slurm integration had to grow a separate Python gateway daemon that its own
design document calls a temporary boundary. And the wire is a PyYAML dump read
back with an unsafe loader, so any peer that can reach an RPC port can execute
code in the receiving process.

This proposal builds DEFw v2 as a C library in a new `src2/` directory beside
the existing `src/`, on top of Mercury and Margo, the RPC and runtime layers of
Argonne National Laboratory's Mochi project. v1 is untouched. The two versions
build and run side by side in one container so they can be measured against
each other.

**Why Mercury.** It is the RPC layer under DAOS, in production on Aurora over
Slingshot, and it already supplies what DEFw would otherwise keep building by
hand: typed encoding, an eager path for small messages, bulk transfer over
registered memory, per-provider fabric knowledge, timeouts and cancellation,
and the Slingshot support that DEFw v1's own transport plan has not yet
reached. Margo adds sequential handlers on user-level threads and per-RPC
profiling. Both are permissively licensed, and reusing another DOE laboratory's
work suits the ORNL mandate.

**What stays ours.** Mercury has no directory, no liveness and no
authentication. Service identity, generations, registration, discovery,
heartbeats and the QFw API surface remain DEFw's. That is the part of DEFw
that is actually specific to this project, and it is where the design effort
belongs.

**The C-first rule.** Anything a C application needs is implemented once, in C.
The directory service becomes a C daemon. Python services become ordinary
`python3` processes that import a thin binding, with no embedded interpreter
anywhere. Python keeps its place as a service and client language without
defining the wire or the object model.

**The main risk** is that QFw's services are Python and would now sit on a C
RPC runtime. Mochi's own documentation warns that Python's global interpreter
lock can stall Mercury's progress loop. The design answers this by keeping
Python off Margo threads entirely, and the first phase's exit criterion is
proving that this holds under concurrent load. If it does not hold, the answer
is no-go.

**How the decision gets made.** Profiling is built in from the first commit and
emits in the vocabulary QFw already uses for benchmarking, so the prototype
produces a like-for-like comparison against v1 on the same workloads,
providers and container. Four phases lead to a comparison report and a
documented go or no-go decision, with success targets fixed in advance so the
evaluation cannot be fitted to the result. The first payoff after a go is the
Slurm plugin calling DEFw directly in C and the gateway daemon being deleted.

## Table of Contents

- [Executive Summary](#executive-summary)
- [Purpose and Scope](#purpose-and-scope)
- [Motivation](#motivation)
- [Goals and Non-Goals](#goals-and-non-goals)
- [Why Mercury and Margo](#why-mercury-and-margo)
- [Architecture Overview](#architecture-overview)
- [What Moves from Python to C](#what-moves-from-python-to-c)
- [Source Layout and Build](#source-layout-and-build)
- [Core Runtime](#core-runtime)
- [Directory Service](#directory-service)
- [RPC Model](#rpc-model)
- [Bulk Data](#bulk-data)
- [Events and Completion Notification](#events-and-completion-notification)
- [Language Bindings](#language-bindings)
- [Profiling and the v1 Comparison](#profiling-and-the-v1-comparison)
- [Configuration and Deployment](#configuration-and-deployment)
- [Coexistence and Migration](#coexistence-and-migration)
- [Security](#security)
- [Relationship to the C-Centric Requirements](#relationship-to-the-c-centric-requirements)
- [Risks and Open Questions](#risks-and-open-questions)
- [Phased Plan](#phased-plan)
- [Success Criteria](#success-criteria)
- [Phase 0 Results](#phase-0-results)
- [Phase 2 Results](#phase-2-results)
- [Phase 3 Results](#phase-3-results)
- [Appendix A: DEFw v1 Inventory](#appendix-a-defw-v1-inventory)
- [Appendix B: Dependencies and Licenses](#appendix-b-dependencies-and-licenses)
- [Appendix C: References](#appendix-c-references)

## Purpose and Scope

This document proposes DEFw v2, a prototype of the Distributed Execution
Framework rebuilt as a C library on top of the Mercury RPC library and the
Margo runtime from the Mochi project at Argonne National Laboratory. The
prototype lives in a new `src2/` directory beside the current `src/` so the
two versions can be built, run and measured side by side.

The prototype exists to answer one question with numbers: does a C-first
DEFw on Mercury perform materially better than the current DEFw, and will it
cost less to maintain, when C applications are first-class callers? The
document describes the architecture, the profiling built in from the start,
the comparison method, and the phased plan to a go or no-go decision.

The document assumes the reader knows DEFw v1 and QFw. Appendix A gives the
v1 inventory the design refers to.

## Motivation

DEFw v1 splits into a C runtime and an embedded Python layer. The C side owns
processes, sockets, the libfabric data path and heartbeats. The Python side
owns everything an application actually calls: the remote proxy model, method
dispatch, the directory service, the peer table, service registration and
attachments. Two consequences of that split are now blocking work.

**A C program cannot join DEFw.** The only entry point is `defw_start()`,
which initialises the embedded CPython interpreter before it starts the
listener. The C-visible RPC call is `defw_send_req(dst, blk, char *yaml)`, and
the YAML it carries is PyYAML's rendering of Python objects, including
`!!python/tuple` and `!!python/object:defw_agent.Endpoint` tags. The Slurm
SPANK plugin runs inside slurmd and srun and cannot embed an interpreter. That
is why the Slurm integration grew a separate Python gateway daemon, plus a
bespoke protocol to reach it, the Quantum Scheduler Gateway Protocol (QSGP).
The Slurm design document in QFw calls that daemon "the temporary C-to-Python
boundary". CUDA-Q and any future C++ integration face the same wall. An issue
asking for exactly this capability, `openQSE/DEFw` issue #9 "Support C
services", has been open since April 2026.

**The wire is Python and it is unsafe.** Every request is `yaml.dump` of the
argument tuple and is read back with `yaml.load(msg, Loader=yaml.Loader)`, the
full loader. Full-loader YAML constructs arbitrary Python objects, so any peer
that can reach the RPC port can execute code in the receiving process. The
Slurm design already treats clients as untrusted, which is why QSGP carries
MUNGE authentication. The wire also binds every participant to the same
CPython version, which is the root of the `defw-python` entry point and the
virtual environment rules in the QFw detailed design.

**The transport work has reached the point of diminishing returns on its
own.** DEFw v1 has its own libfabric transport plan, designed in
`docs/libfabric-transport-design.md` in the QFw repository and delivered in
four phases. Phases 0, 1 and 3 are merged, as `openQSE/DEFw` pull requests #15
and #16. They gave DEFw an OFI data path, where OFI is the OpenFabrics
Interfaces API that libfabric implements, and RMA attachments, where RMA is
remote memory access. Along the way they reproduced provider
knowledge that mature HPC RPC libraries already encode: memory registration
modes, key management, virtual-address versus offset addressing, an eager
buffer that truncates at 256 KiB and falls back to TCP. Phase 2, Slingshot
bring-up, has not started. Most of that remaining work is exactly what
Mercury already does, including the Slingshot provider.

Amir Shehata's C-centric requirements document, `docs/requirements-c.md` on
the `release/v0.1` branch of the QFw repository, reaches the same conclusion
from the API side. DEFw needs a stable C interface, a private binary wire,
typed requests and responses, and a bulk path that does not change the service
API. Its adoption gate asks for a
bounded prototype compared against Mercury and Margo before any generator work
starts. This proposal is that prototype, with Mercury and Margo chosen as the
foundation rather than as the comparison target. The relationship to the
individual requirements is in
[Relationship to the C-Centric Requirements](#relationship-to-the-c-centric-requirements).

## Goals and Non-Goals

### Goals

1. A C application links one library, joins a DEFw deployment, resolves a
   service through the directory, calls typed RPCs, moves bulk data and
   receives events, without an embedded interpreter anywhere in the process.
2. Everything a C application needs is implemented once in C. Other
   languages bind to that C library rather than re-implementing it.
3. Python remains a first-class client and service language through a thin
   binding, so existing QFw services and the Qiskit backend can move with
   small adapters rather than rewrites.
4. Mercury and Margo carry RPC, serialization, progress, bulk transfer and
   fabric support. DEFw keeps what is specific to it: the directory, service
   identity and generations, registration, liveness, configuration, and the
   QFw API surface.
5. Profiling is built in from the first commit, emits in the vocabulary of
   the QFw benchmarking design, and produces a like-for-like comparison with
   v1 on the same workloads and providers.
6. v1 and v2 coexist in one tree and one container. QFw can switch one
   process role at a time.

### Non-Goals

- Backward compatibility with the v1 wire or with the v1 Python remote-object
  model. v2 does not carry YAML, `instantiate_class`, `destroy_class` or
  `class_id`.
- A code generator. Typed request and response structures are hand-written
  Mercury proc definitions in the prototype. A generator can target the same
  macros later if the method count justifies it.
- Replacing the QFw launcher, the experiment and suite framework, or the
  telnet shell. They stay in Python and out of scope for the prototype.
- Authentication. v2 keeps the v1 posture and leaves a hook for it.
- Slingshot validation inside the prototype phases. The design keeps the
  provider swap to a configuration change, and Slingshot measurement is the
  first task after the go decision.

## Why Mercury and Margo

Mercury is a C RPC library built for HPC. Its network abstraction layer has
plugins for libfabric, UCX and shared memory. It provides registered RPCs
with encoded request and response structures, an eager path for small
messages, and bulk transfers over registered memory for large ones. Margo
sits on Mercury and Argobots and turns Mercury's callback model into
sequential code on user-level threads: a forward blocks the calling thread,
handlers run in a pool separate from the progress loop, and timeouts and
cancellation are library calls.

The evidence that the stack is production-grade is direct. Every byte of DAOS
traffic goes through Mercury via DAOS's CaRT layer, including the Aurora
deployment over Slingshot. Mercury's maintainer works on the DAOS side, so
DAOS's needs drive Mercury's roadmap. The HDF5 asynchronous VOL connectors and
every Mochi data service use the same stack.

### What the stack supplies, mapped to what DEFw would otherwise build

| Concern | DEFw v1 today | Still to build if DEFw rolls its own | Mercury and Margo |
| --- | --- | --- | --- |
| RPC core | Message header, dispatch table, blocking semantics in Python | Framing, typed dispatch, cancellation, timeouts, request correlation in C | Registered RPCs, forward and respond, timed forward, cancel, request correlation, handle lifetimes |
| Serialization | `yaml.dump` and the unsafe loader | A private fixed-layout wire, pack and unpack code, fingerprints | `hg_proc` functions and the `MERCURY_GEN_PROC` macro. Native byte order by default, XDR as a build option |
| Eager versus bulk | 256 KiB eager buffer, truncation, TCP fallback, base64 inline attachments | Size classes and a rendezvous protocol | Automatic. Small bulk rides eagerly, large bulk uses registered memory |
| Bulk and RDMA | Phase 3 `fi_read` rendezvous, validated on tcp and sm2, no registration cache | Registration cache, scatter-gather, push semantics | Bulk handles, push and pull, segments, registration cache |
| Provider knowledge | Discovered by hand: `mr_mode` 0, offset addressing, key management, `FI_MR_LOCAL` disables RMA | The same again for cxi | Inside the libfabric plugin, per provider |
| Slingshot | Phase 2 not started | Bring-up, local registration, tuning | Supported through the cxi provider on SHS 11 since Mercury 2.4.0 |
| Same-node shortcut | sm2 provider by configuration | Selection logic | `auto_sm` uses shared memory for local peers automatically |
| Container fallback | tcp and sm2 providers | Keep working | `ofi+tcp` and `na+sm` |
| Progress model | Listener thread plus OFI progress thread beside the interpreter | Keep working | Progress loop on its own execution stream, handlers on a pool |
| Concurrency in services | One Python worker thread per process | Handler threads in C | Handler pool of user-level threads |
| Profiling | `Time taken in` log lines, QFw Phase 1 spans | C-level timers | Per-RPC count, elapsed time and call path, enabled by configuration |
| C++ and Python | SWIG wrappers | Bindings for each | Thallium for C++, PyMargo for Python, or bindings over the DEFw C API |
| Maintenance of the RPC engine | DEFw | DEFw | Argonne, Intel and HPE, with DAOS as the anchor tenant |

### What stays DEFw's, and the honest costs

- **No directory.** Mercury has addresses, not names. Discovery, service
  identity, generations, reservation-aware selection, registration and
  lifecycle remain DEFw. This is the part of DEFw that is specific to QFw and
  it is where the design effort belongs.
- **No liveness.** Mercury has no heartbeats. A failed forward reports an
  error, and that is all. v2 keeps a heartbeat between services and the
  directory, implemented with Margo timers.
- **No authentication.** Same as v1 today.
- **The GIL is the real risk.** PyMargo documents that the GIL is not
  Argobots-aware, that a thread blocking on it can stall the Mercury progress
  loop, and that Python is best used for clients of C services or for
  Python-only services that accept the constraint. QFw's QPM services are
  Python. The design answer is in [Language Bindings](#language-bindings):
  Margo threads never execute Python, and Python handlers run on ordinary
  Python threads fed by a queue. The prototype's first exit criterion proves
  this under load.
- **Typed Python conversion is not free.** Whatever binding is used, matching
  the encoded structures on both sides is DEFw's work. It is the same work the
  C-centric requirements assign to a generated Python adapter.
- **Dependencies.** Mercury, Argobots, json-c and libfabric. The document
  tier is JSON, so it adds none. All are packaged in Spack. The container
  builds them from source the way it already builds libfabric.
- **One network plugin per Margo instance.** A process talks to every peer
  through the plugin its address string names. A deployment therefore picks
  one plugin, `ofi+tcp` in the container and `ofi+cxi` on Slingshot, and the
  directory address is published at startup rather than assumed. Mixed
  deployments are an open question with a known answer, a second Margo
  instance, if one is ever needed.
- **Version pinning.** Mercury and Margo release often. v2 pins exact
  versions in the build and moves them deliberately.

### Alternatives considered

| Option | Why not |
| --- | --- |
| Keep building on the phase 0 to 3 transport | The remaining work, Slingshot, registration caching, cancellation, typed encoding and diagnostics, is a re-implementation of Mercury with a team of one to two people. |
| gRPC and protobuf | HTTP/2 over TCP with no fabric path, and a C++ native API rather than a C one. Ruled out by the C-centric requirements for the same reasons. |
| Thrift, Cap'n Proto, FlatBuffers | Serialization and stubs without an HPC transport, bulk path or fabric support. |
| UCX directly | A transport, not an RPC layer, and no Slingshot provider. Mercury can use UCX beneath it if a site prefers it. |
| A bespoke fixed-layout wire plus a Clang-based generator, per the C-centric requirements | Solves the API problem but not the transport, bulk or diagnostics problems, and is a compiler-tooling commitment. The generator can still target Mercury proc macros later. |

## Architecture Overview

The first diagram shows the layering, from a caller down to the wire. Shaded
boxes are code DEFw owns. Unshaded boxes are the upstream Mochi stack.

```mermaid
flowchart TB
    CApp["C application<br/>SPANK plugin, CUDA-Q, tools"]
    CppApp["C++ application"]
    PyApp["Python application<br/>Qiskit backend, scripts"]

    CppHdr["C++ header wrapper"]
    PyBind["defw2 Python package<br/>thin cffi binding"]

    Lib["libdefw2<br/>runtime and identity, directory client,<br/>typed RPC, document tier, bulk,<br/>event sinks, telemetry"]

    Margo["Margo<br/>user-level threads, timers,<br/>timeouts, per-RPC profiling"]
    Mercury["Mercury<br/>registered RPCs, encoding,<br/>eager path, bulk transfer"]
    NA["Network plugins<br/>ofi+tcp, ofi+cxi, na+sm, ucx"]
    Wire(["Fabric or sockets"])

    CApp --> Lib
    CppApp --> CppHdr --> Lib
    PyApp --> PyBind --> Lib
    Lib --> Margo --> Mercury --> NA --> Wire

    classDef ours fill:#dbe6f6,stroke:#2f4e8f,stroke-width:1px,color:#12233f
    classDef upstream fill:#eeeae0,stroke:#8a7a4e,stroke-width:1px,color:#33301f
    classDef caller fill:#e4efe8,stroke:#2f7a57,stroke-width:1px,color:#123326
    class Lib,PyBind,CppHdr ours
    class Margo,Mercury,NA upstream
    class CApp,CppApp,PyApp caller
```

The second diagram shows the processes in a running deployment and what each
one calls. Every process in the picture links `libdefw2`.

```mermaid
flowchart LR
    Cli["Application<br/>C, C++ or Python<br/>client"]
    Dir[("defw2-dirsvc<br/>C daemon<br/>records, generations,<br/>liveness")]
    CHost["defw2-host<br/>C service plugin"]
    PySvc["python3 + defw2<br/>Python service<br/>such as QPM"]

    Cli -- "resolve_services" --> Dir
    CHost -- "register, heartbeat" --> Dir
    PySvc -- "register, heartbeat" --> Dir
    Cli -- "typed RPC and bulk" --> CHost
    Cli -- "typed RPC and bulk" --> PySvc
    CHost -. "events" .-> Cli
    PySvc -. "events" .-> Cli

    classDef svc fill:#dbe6f6,stroke:#2f4e8f,stroke-width:1px,color:#12233f
    classDef dir fill:#f6e7d8,stroke:#9a6a12,stroke-width:1px,color:#3b2a08
    classDef cli fill:#e4efe8,stroke:#2f7a57,stroke-width:1px,color:#123326
    class CHost,PySvc svc
    class Dir dir
    class Cli cli
```

Three process roles survive from v1, with different bodies.

| Role | v1 | v2 |
| --- | --- | --- |
| Directory service | `defwp` running the Python `svc_dirsvc` module over SQLite | `defw2-dirsvc`, a C daemon that is one Margo provider |
| Service | `defwp` hosting a Python service class through the embedded interpreter | Either `defw2-host` loading a C service plugin, or a normal `python3` process that imports `defw2` and hosts a Python service |
| Client or agent | `defwp` in command-line or interactive mode running Python | Any process that links `libdefw2`, in any language |

The inversion in the service and client roles is the heart of the change.
v1 embeds Python inside a C launcher. v2 puts the C library inside whatever
process the application already is. A Python service is an ordinary Python
program that imports a package. There is no `defwp`, no `defw-python`, and no
requirement that DEFw and the application share a CPython build.

Every process in a deployment has one Margo instance, one runtime identity
and one network address. A client that wants to receive events also listens,
which Margo supports in the same instance.

## What Moves from Python to C

The rule from the request is simple. Anything a C application needs must
exist in C, once. The table applies that rule to v1's Python infrastructure.

| v1 Python component | What it does | v2 location | Notes |
| --- | --- | --- | --- |
| `defw_remote.BaseRemote` | Remote proxy, `instantiate_class`, `method_call`, `destroy_class` | C typed stubs and the document tier in `libdefw2` | The per-connection object model is replaced by explicit handles. See [RPC Model](#rpc-model). |
| `defw_workers` | Worker thread, blocking waits, request and response dispatch, YAML encode and decode | Margo handlers and forwards in C. A Python handler queue in the binding | No YAML anywhere. |
| `svc_dirsvc`, `defw_directory` | Directory service, records, generations, resolve and query | `defw2-dirsvc` in C, directory client in `libdefw2` | Same record model as the QFw detailed design. |
| `defw_peers` | Peer table driven by C lifecycle events | Binding cache inside the directory client | Peer liveness collapses into binding validity. |
| `defw_agent.Endpoint`, `defw.Myself` | Endpoint identity, local host facts | `defw2_identity_t` and the record's endpoint block | Address is a Margo address string. |
| `defw_attachments` | Transparent large-buffer detection, base64 inline, RMA descriptors | Bulk handles inside typed structs, tensor descriptors | Mercury owns eager versus bulk. |
| `api_events`, `defw_event_baseapi` | Server-to-client events, each a blocking remote call to a `BaseEventAPI` object in the client. v1's `PY_EVENT` message type is never sent | Event sinks and a publisher in C | See [Events and Completion Notification](#events-and-completion-notification). |
| `defw.configure_defw`, YAML role configs | Configuration from YAML and `DEFW_*` environment | C configuration reader for the same environment names plus a Margo JSON file | QFw's launcher contract is preserved. See [Configuration and Deployment](#configuration-and-deployment). |
| `defw_exception` | Error classes | `defw2_status_t` with categories | Structured errors cross the wire as codes and text. |
| `defw_common_def` registries | Class and singleton registries | Not needed | Providers are singletons by construction. |
| `svc_launcher` | Launch and monitor remote processes | Stays Python | Orchestration, not something C callers need. QFw has its own launcher. |
| `defw.Suites`, experiments, `defw_test_runner` | Test and experiment framework | Stays Python, gains a v2 target | Drives v2 through the Python binding. |
| Telnet shell, `defw_cmd` | Interactive access to a running agent | Out of scope | A future `defw2ctl` can query the directory and a process's status RPCs. |

The C side of v1 moves too, but as knowledge rather than code. The transport
vtable, the TCP framing, the OFI endpoint and the RMA rendezvous are replaced
by Mercury. The header identity check by UUID, the heartbeat discipline, the
peer lifecycle events and the message-version gate all reappear in v2 as
directory and registration semantics.

## Source Layout and Build

v2 lives beside v1 in the DEFw repository.

```text
DEFw/
  src/                      v1, unchanged
  src2/
    CMakeLists.txt
    include/defw2/
      defw2.h               runtime: init, finalize, identity, status
      defw2_types.h         shared wire types, status categories, header
      defw2_dir.h           directory client: resolve, register, heartbeat
      defw2_rpc.h           typed RPC declarations per API
      defw2_doc.h           document tier: JSON call and serve
      defw2_bulk.h          bulk and tensor descriptors
      defw2_event.h         event sinks and delivery
      defw2_service.h       service host: providers, handler queue
      defw2_telemetry.h     profiling switches and export
    core/                   runtime, config, logging, identity
    rpc/                    proc definitions, typed stubs, document tier
    dir/                    directory client and binding cache
    dirsvc/                 defw2-dirsvc daemon
    bulk/                   bulk helpers
    event/                  event sinks and reverse RPC
    telemetry/              timers, span records, OTLP JSON writer
    host/                   defw2-host and the C plugin ABI
    services/
      echo/                 reference C service used by the benchmarks
    qpm/                    the typed QPM APIs
    bindings/python/
      defw2/                Python package
      defw2/compat/         v1 names on v2, and the v1 QPM adapter
      defw2-python          the launcher for v1 code
      cffi_build.py         binding build
    bench/                  defw2-bench client and service
    tests/                  C contract tests and Python binding tests
  docs/
    design_v2.md            this document
```

CMake integration is one option and one subdirectory.

```cmake
option(DEFW_BUILD_V2 "Build the DEFw v2 prototype" OFF)
if(DEFW_BUILD_V2)
    add_subdirectory(src2)
endif()
```

`src2/CMakeLists.txt` finds `mercury`, `margo`, `argobots` and `json-c`
through pkg-config, builds `libdefw2.so`, `defw2-dirsvc`, `defw2-host`,
`defw2-bench`, the echo service plugin and the Python package. Installation
adds `<prefix>/lib/libdefw2.so`, `<prefix>/include/defw2/`,
`<prefix>/bin/defw2-*`, `<prefix>/lib/cmake/DEFw2/` and the Python package
under the existing site-packages install directory. Nothing in the v1 build
changes. The default of `OFF` keeps every existing CI job and every existing
install identical until the option is turned on.

The public headers are written for bindings. They use opaque handles, plain
structs with fixed-width fields, explicit ownership on every returned buffer,
and no callbacks that a foreign runtime would have to service from a Margo
thread.

## Core Runtime

### Initialisation

```c
defw2_rt_t *rt = NULL;
defw2_config_t cfg;
defw2_config_from_env(&cfg);                 /* DEFW_* and DEFW2_* names */
defw2_rc_t rc = defw2_init(&cfg, &rt);       /* one Margo instance, identity, telemetry */
...
defw2_finalize(rt);
```

`defw2_init` generates the runtime identity, a UUID as in v1, starts one
Margo instance in server mode when the process registers services or event
sinks and in client mode otherwise, and installs the telemetry hooks. The
Margo instance is created with `margo_init_ext` and a JSON configuration, so
pools, execution streams, the progress thread and profiling switches are
deployment settings rather than code. The runtime keeps the progress loop on
a dedicated execution stream in every configuration. That is a fixed design
rule rather than a tuning choice, because it is what keeps foreign runtimes
away from the network.

### Identity

| Field | Source | Purpose |
| --- | --- | --- |
| `runtime_id` | Generated at init | Identifies one process lifetime. Carried in every registration and in the RPC header. |
| `address` | Margo self address, as a string | The only thing a peer needs to reach this process. |
| `node_name`, `hostname`, `pid` | Environment and system | Operator metadata in directory records. |

There is no separate connection-block UUID, listen port or parent tuple. A
Margo address string carries the provider and the endpoint together, for
example `ofi+tcp://10.0.0.5:8090` or `ofi+cxi://cxi0:120`.

### Status model

Every RPC returns a `defw2_status_t` before any payload.

```c
typedef struct {
    int32_t   code;       /* 0 on success, negative DEFw code otherwise */
    uint32_t  category;   /* stable category for callers to branch on */
    char     *message;    /* owned, may be NULL, freed by the generated free */
} defw2_status_t;
```

Categories cover transport failure, timeout, cancelled, not found, version
mismatch, invalid argument, and the QPM outcomes the QFw requirements name:
invalid reservation, insufficient allowance, pending capacity, policy delayed,
expired reservation, scheduler failure and provider failure. v1's exception
classes map onto these categories in the Python binding.

### Logging

`libdefw2` logs through one function with the v1 levels, to stderr by default
and to a file under `DEFW_LOG_DIR` when set. Mercury and Margo logging is
routed through the same sink so one file tells the whole story.

## Directory Service

The directory is the part of DEFw that Mercury does not replace, and the v2
directory implements the record and lifecycle model already specified in the
QFw detailed design, `docs/detailed-design.md` on the `release/v0.1` branch of
the QFw repository. Nothing below changes that model. It moves it from
Python and SQLite into a C daemon with in-memory state.

### Records

```yaml
service_id: qpm-iqm-ornl
service_type: qfw.qpm
runtime_id: 6a3ef0b2-...
generation: 1
state: UP
address: ofi+tcp://qpm-host.example.org:8095
endpoint:
  node_name: qpm_iqm
  hostname: qpm-host.example.org
  pid: 12345
api_bindings:
  - binding_name: execution
    api_id: qfw.qpm.execution
    api_version: 1
    provider_id: 1
  - binding_name: telemetry
    api_id: qfw.qpm.telemetry
    api_version: 1
    provider_id: 2
selector:
  name: IQM-20q
  aliases: [ornl-iqm-20q]
  resources: [IQM-20q]
registered_at: ...
last_heartbeat: ...
retention_deadline: null
```

The binding record changes shape because there is no module or class to
import any more. A binding names an API by identifier and version and gives
the Margo provider identifier that serves it. A client resolves a binding,
looks up the address, and forwards typed RPCs to that provider. Clients never
learn which language implements the service.

A record also carries a `properties` map that the service fills in. The
directory stores and returns it without defining the names or the values, as
`openQSE/DEFw` #20 left v1. Anything a service wants callers to see lives
there, and adding one needs no DEFw release.

### Operations

| RPC | Caller | Behaviour |
| --- | --- | --- |
| `register_service` | A service at startup | Validates the record, rejects a live conflicting runtime for the same `service_id`, assigns or increments the generation, marks the record `UP`, returns the generation. |
| `heartbeat` | A service, on a Margo timer | Refreshes `last_heartbeat`. Carries `service_id`, `runtime_id` and generation so a stale process cannot refresh a newer record. |
| `deregister_service` | A service at shutdown | Marks `DEREGISTERED`, clears the address, sets the retention deadline. |
| `resolve_services` | Clients | Filters by `service_type`, selector name or resource, `binding_name`, API version, and properties. A property filter matches on equality by default. A caller that needs a bitmask match, which v1 hard-codes for `qpm_type` and `qpm_capabilities`, names those properties in the request, so the directory keeps no vocabulary of its own. Returns records with the selected binding. Omits `DOWN`, `TIMED_OUT` and `DEREGISTERED` records. |
| `query_directory` | Operators | Everything, including inactive records until retention expires. |
| `get_generation` | Clients and services | Current generation for a `service_id`. |
| `subscribe` | Clients, optional | Registers an event sink for record changes, so a client hears of a restarted service without polling. The directory sends `SERVICE_CONNECTED` when a matching record becomes `UP` and `SERVICE_DISCONNECTED` when it stops being `UP`, each with its reason and the record, in the order it records them. Narrows by `service_id` and `service_type`. Lasts until `unsubscribe` or until a delivery to the sink fails. |
| `unsubscribe` | Clients | Ends a subscription. |
| `get_runtime_id` | Clients that subscribe | The directory's own runtime ID, which is new each time it starts and is every directory event's source. A client that asks now and then sees a restart, after which its subscriptions are gone. |

### Liveness

Mercury reports failures per call, not per peer. v2 therefore keeps an
explicit heartbeat. Each service runs a Margo timer that sends `heartbeat`
at a configured interval. The directory runs a timer that scans records and
marks any record whose `last_heartbeat` is older than the timeout as
`TIMED_OUT`. A client whose forward to a service fails with a transport
error marks its cached binding invalid and re-resolves. A service that
recovers re-registers with a new `runtime_id` and receives a new generation,
and the directory ignores late heartbeats from the old one. The intervals are
configuration and default to values comparable to v1.

```mermaid
sequenceDiagram
    autonumber
    participant Svc as Service process
    participant Dir as defw2-dirsvc
    participant Cli as Client

    Svc->>Dir: register_service(record, runtime_id)
    Dir-->>Svc: accepted, generation 1
    loop every heartbeat interval
        Svc->>Dir: heartbeat(service_id, runtime_id, 1)
    end
    Cli->>Dir: resolve_services(service_type, resource, binding)
    Dir-->>Cli: record + selected binding + address
    Cli->>Svc: typed RPC to provider_id
    Svc-->>Cli: typed response
    Note over Dir: heartbeat timeout scan marks TIMED_OUT
    Cli->>Svc: typed RPC fails with transport error
    Cli->>Dir: resolve_services again
    Dir-->>Cli: no active record, or a new generation
```

### Storage

The prototype keeps directory state in memory, with a JSON snapshot written
on change for operators and for post-mortem inspection. v1 uses SQLite. Whether
v2 needs durable state across a directory restart is an open question. The
QFw design treats a restarted directory as a new generation of everything,
which argues for in-memory state, and a service re-registers on the next
heartbeat failure in any case.

### Bootstrap

A client or service needs the directory address before it can resolve
anything. v1 uses the parent host and port from the environment. v2 keeps
that for `ofi+tcp`, where the directory can be started on a fixed port and
its address is `ofi+tcp://host:port`. For providers without IP addressing,
such as cxi, the directory writes its address to a file at startup and the
launcher exports the path. Both forms are accepted by
`defw2_config_from_env`, which prefers `DEFW2_DIRSVC` when set and otherwise
composes the address from the v1 parent variables.

## RPC Model

### Two tiers

v2 carries every call in one of two tiers, over the same Mercury instance.

**Typed tier.** A method has a Mercury RPC with hand-written input and output
structures. This tier is for stable, high-rate or latency-sensitive methods,
and it is the tier C callers use.

**Document tier.** A method is carried by one generic RPC whose payload is a
JSON document. This tier is for methods that are still changing, that return
provider-shaped nested data, or that belong to a Python service that has not
been typed yet. It is what keeps the long tail of QFw's API off the schema
treadmill, and it is the v2 form of the dynamic path that requirement CAPI-007
of Amir's C-centric requirements keeps alive for experimental and untyped
services.

Both tiers share one header and one status structure, so profiling, tracing,
versioning and error handling do not depend on the tier. The path a call takes
is the same in both tiers once the payload is encoded.

```mermaid
flowchart TB
    Call["Caller invokes a method"]
    Tier{"Is the method<br/>typed?"}
    Typed["Typed stub encodes the<br/>declared request structure"]
    Doc["Document tier sends<br/>a JSON document"]
    Fwd["Fill the DEFw header,<br/>forward with a timeout"]
    Size{"Payload<br/>large?"}
    Eager["Eager: the payload rides<br/>inside the message"]
    BulkPath["Bulk: registered memory,<br/>transferred separately"]
    Decode["Provider decodes and validates<br/>lengths, counts and reservation"]
    Lang{"Service<br/>language?"}
    CH["C handler runs on<br/>the Margo handler pool"]
    PyH["Call queued to a<br/>Python service thread"]
    Resp["Status and response<br/>encoded back to the caller"]

    Call --> Tier
    Tier -- yes --> Typed
    Tier -- no --> Doc
    Typed --> Fwd
    Doc --> Fwd
    Fwd --> Size
    Size -- no --> Eager
    Size -- yes --> BulkPath
    Eager --> Decode
    BulkPath --> Decode
    Decode --> Lang
    Lang -- C --> CH
    Lang -- Python --> PyH
    CH --> Resp
    PyH --> Resp

    classDef choice fill:#f6e7d8,stroke:#9a6a12,color:#3b2a08
    classDef done fill:#e4efe8,stroke:#2f7a57,color:#123326
    class Tier,Size,Lang choice
    class Resp done
```

Mercury decides eager against bulk on its own, so there is no size threshold
for DEFw to tune and no equivalent of v1's 256 KiB truncation.

```c
MERCURY_GEN_PROC(defw2_hdr_t,
    ((hg_uint32_t)(api_version))
    ((hg_uint64_t)(correlation_id))
    ((hg_const_string_t)(runtime_id))
    ((hg_const_string_t)(traceparent))
    ((hg_uint64_t)(client_send_ns)))

MERCURY_GEN_PROC(defw2_status_t,
    ((hg_int32_t)(code))
    ((hg_uint32_t)(category))
    ((hg_const_string_t)(message)))
```

### Typed tier

Each API category from the QFw detailed design is one Mercury provider with
its own provider identifier and its own set of registered RPC names of the
form `defw2.<api>.<method>`. The prototype typed the hot path, and
`evaluate`, the admission dry run a Slurm plugin asks before reserving,
was typed after it.

| API | Typed methods |
| --- | --- |
| `qfw.dir` | `register_service`, `heartbeat`, `deregister_service`, `resolve_services`, `query_directory`, `get_generation`, `subscribe`, `unsubscribe`, `get_runtime_id` |
| `qfw.qpm.control` | `is_ready`, `get_service_status` |
| `qfw.qpm.admission` | `reserve`, `evaluate`, `renew`, `release`, `cancel`, `get_reservation` |
| `qfw.qpm.execution` | `async_run`, `sync_run`, `read_cq`, `peek_cq`, `task_status`, `cancel_task`, `delete_circuit`, `register_event_notification` |
| `qfw.echo` | `echo`, `echo_bulk`, used by the benchmarks |

The execution request shows the shape. The public structures are plain C
and the stubs take them whole, so a caller never sees Mercury. The wire
structures that mirror them live inside `libdefw2`.

```c
typedef struct {
    defw2_qpm_ctx_t      ctx;          /* reservation_id and token, every call */
    defw2_qpm_circuit_t  circuit;      /* format, then OpenQASM text or QPY bytes */
    uint32_t             num_qubits;
    uint32_t             num_shots;
    const char          *compiler;
    bool                 return_statevector;
    bool                 has_timeout;  /* a zero timeout is not "none" */
    uint64_t             timeout_ms;
    bool                 cancel_on_timeout;
    const char          *extra;        /* JSON: the rest of v1's info dict */
} defw2_qpm_run_req_t;

typedef struct {
    const char     *outcome;           /* "ACCEPTED", "INVALID_RESERVATION", ... */
    const char     *lifecycle_state;
    const char     *cid;               /* a UUID string in QFw */
    uint64_t        qtask_id;
    uint64_t        reservation_id;
    const char     *reason, *message;
    bool            completion_ready;
    defw2_tensor_t  statevector;       /* described whether or not it arrived */
    bool            statevector_delivered;
    const char     *extra;             /* JSON: the rest of v1's answer */
    void           *arena;
} defw2_qpm_task_t;

defw2_rc_t defw2_qpm_async_run(defw2_binding_t *qpm,
                               const defw2_qpm_run_req_t *req,
                               const defw2_call_opts_t *opts,
                               defw2_qpm_task_t *out, defw2_status_t *status);
void defw2_qpm_task_free(defw2_qpm_task_t *task);
```

Every answer has two layers. The typed fields are what a C caller branches
on. `extra` is a JSON object carrying everything else the service said, so
the provider-shaped parts of a QPM's answer, such as a result's counts and
metadata or a reservation decision's estimates, travel without a schema per
provider, and the compatibility layer can rebuild the exact dictionary a v1
caller expects. Outcomes are data and failures are status: a task whose
reservation does not match comes back as outcome `INVALID_RESERVATION` with
a status of OK, as v1 callers expect, while a service that cannot answer at
all fails the status. JSON rather than CBOR for `extra`, because json-c and
Python's `json` are already present and nothing in C parses it.

Building the QPM tier corrected three things in the first sketch of this
section. A circuit is a format and bytes, because QFw sends QPY as well as
OpenQASM. A circuit identifier is a string, because QFw's is a UUID.
`qubit_mapping` travels in `extra`, because QFw's is a map from logical
qubit to a physical qubit's name rather than a list of integers.

Inside, every stub takes the same path: fill the header, create a Margo
handle for the binding's address and provider identifier, call
`margo_provider_forward_timed`, copy the answer into an arena the caller
frees, and record the profiling sample. The provider side is one path too:
decode, check the version, run the service, push any bulk result, check the
answer fits the wire, encode, record. A method costs only its own
conversions. A timeout cancels the request and returns the timeout category.
Every answer has one free function, which is the whole ownership rule for
callers.

A stub makes its handle with the identifier the call goes out as, which has
the provider in it. The runtime registers that identifier itself, under a
lock of its own, before the first call to an RPC on a provider. Left to a
Margo older than 0.24.4, it would be registered on the first forward, with
nothing between Margo's check and its registration. Threads making that
first call at once could all register it. Mercury then frees the first
registration while a handle still uses it, and the reply is decoded through
freed memory (`mochi-hpc/mochi-margo` issue #325). Margo 0.24.4 serializes
that registration itself, and registering first keeps an older Margo safe.
A process that already serves the API on that provider keeps the
registration it has, with the service's handler.

Requests and responses follow the constraints in the C-centric requirements:
fixed-width scalars, counted arrays, strings with explicit lengths on the
wire, no raw pointers, optional values with explicit presence, and bulk
descriptors for large data. The Mercury proc functions validate lengths and
counts on decode, and the handler validates semantic bounds before it touches
a payload.

### Document tier

```c
MERCURY_GEN_PROC(defw2_doc_in_t,         /* defw2.<api>.document */
    ((defw2_hdr_t)(hdr))
    ((defw2_str_t)(method))
    ((defw2_text_t)(document)))          /* a JSON object of named arguments */

MERCURY_GEN_PROC(defw2_doc_out_t,
    ((defw2_wire_status_t)(status))
    ((defw2_text_t)(document)))          /* the JSON answer */
```

One RPC per API, `defw2.<api>.document`, is registered on the provider that
serves the API's typed methods. So a document shares that provider's queue,
header, version check, status and spans, and its span names the document's
own method. A request is a JSON object of named arguments, and an answer is
any JSON value. Both travel inside the message, so each is at most 4 MiB.

JSON replaced the CBOR first proposed here, in Phase 3. Phase 2 chose JSON
for `extra`, json-c and Python's `json` are already present, and C never
parses a document, so to C it is only text. A method name must be an
identifier that does not start with an underscore, because a Python service
looks it up by name. The client refuses any other name before it sends, and
the provider refuses it before the service sees it.

The QPM has six APIs. Control, admission and execution have typed methods,
and their other methods are documents. Admission policy, scheduler and
telemetry are documents alone, each on a provider of its own, 6, 7 and 8, so
a slow telemetry query never holds up control. That is how the 30 QPM
methods v2 has not typed run. A method can be typed later without touching
the document path.

### Object model

v1 creates a server-side object per client proxy and addresses it by
`class_id`. v2 has no remote objects. A service is a provider, which is a
singleton by construction. State that belongs to one caller travels in the
request as an explicit identifier. The QPM APIs already do this with
`reservation_id` and circuit or task identifiers, so they need no session
concept. A service that genuinely needs per-client state can expose a typed
`open_session` and `close_session` pair and key its state by the returned
session handle, which the C-centric requirements call a remote handle. The
prototype does not need one.

Singleton semantics in v1 are the default in v2. Per-connection semantics
become explicit sessions. Module reloading on dispatch does not exist.

### Versioning

Every registration carries `api_id` and `api_version`. Every RPC header
carries the caller's `api_version`. A provider rejects a mismatched major
version with the version-mismatch category before decoding the payload. The
Mercury RPC name includes the API identifier, so two versions of one API can
be registered as distinct providers during a transition. This satisfies
requirements CWIRE-006 and CWIRE-007 of Amir's C-centric requirements, which
ask that every binding verify interface compatibility before invoking a method
and that a mismatch produce a structured error rather than a best-effort
interpretation. It does so without a separate fingerprint mechanism in the
prototype.

## Bulk Data

Large values never travel inside a request or response. They travel as
Mercury bulk transfers described by a small descriptor in the typed
structure.

```c
typedef struct {                   /* what a request lends */
    hg_uint64_t  capacity;
    hg_bulk_t    handle;           /* null when nothing is lent */
} defw2_wire_result_t;

typedef struct {                   /* what an answer describes */
    hg_uint32_t  dtype;            /* DEFW2_DTYPE_* : u8, i32, f64, c128, ... */
    hg_uint32_t  rank;             /* at most DEFW2_TENSOR_RANK_MAX */
    hg_uint64_t  shape[DEFW2_TENSOR_RANK_MAX];
    hg_uint64_t  nbytes;
    hg_uint8_t   delivered;
} defw2_wire_tensor_t;
```

Two directions are supported.

- **Request payloads.** The client registers its buffer with
  `margo_bulk_create`, puts the handle in the descriptor, and the handler
  pulls the data with `margo_bulk_transfer` into a server buffer. Mercury
  embeds small bulk data in the eager message automatically, so a 4 KiB
  parameter array costs no extra round trip and a 64 MiB statevector uses
  registered memory, with no threshold to tune in DEFw.
- **Result payloads.** When the client knows the result size, as it does for
  a statevector from `num_qubits`, it registers a writable buffer and lends it
  with the call that collects the result: `read_cq`, `peek_cq` or
  `sync_run`. The handler pushes the result into it and the answer carries
  only the descriptor. The buffer is not lent with `async_run`, because the
  result exists only once the task completes, after `async_run` has
  returned, and the thread that sees a Python task complete cannot drive a
  Margo transfer. A buffer that is missing or too small gets the size it
  needs back, and `read_cq` leaves the completion queued for the retry, so
  a caller that does not know the size asks once without a buffer and then
  again with one.
  When the size is unknown and the service cannot hold the result, the
  response could carry a server-owned bulk handle for the client to pull,
  followed by a `defw2.bulk.release` so the server can drop its
  registration. That is the shape of the phase 3 acknowledgement in v1,
  implemented with library calls rather than a custom message type. Nothing
  needs it yet, so it is not built.

The two result forms are worth seeing side by side, because they differ in who
owns the memory and who releases it.

```mermaid
sequenceDiagram
    autonumber
    participant C as Client
    participant S as Service

    rect rgb(228, 239, 232)
    Note over C,S: Known result size, such as a statevector from num_qubits
    C->>C: register a writable buffer
    C->>S: request carries result_buffer descriptor
    S->>C: push result into the client buffer
    S-->>C: response carries only shape and length
    end

    rect rgb(246, 231, 216)
    Note over C,S: Unknown result size
    S->>S: register a server-owned buffer
    S-->>C: response carries a bulk handle
    C->>S: pull the data
    C->>S: defw2.bulk.release
    S->>S: drop the registration
    end
```

Tensor descriptors carry element type, rank and shape so the Python binding
can hand back a NumPy array without copying, and so a C caller can validate
`nbytes` against `shape` before trusting either. The registration cache and
the provider-specific registration rules are Mercury's.

**Server buffers.** A handler that pulls a payload needs a buffer of its own
for it, and allocating one for each call costs more than the transfer at
large sizes. glibc maps a block over 32 MiB afresh every time, so each call
faults in and zeroes new pages and unmaps them after, and on Slingshot
registering memory pins it. So each runtime keeps a pool of registered
buffers and lends them to its handlers, through `defw2_bulk_get` and
`defw2_bulk_put` in `src2/rpc/defw2_bulk_pool.h`. A buffer is the size asked
for rounded up to a power of two, from 64 KiB. The pool holds at most
`DEFW2_BULK_POOL_MIB`, lent or idle, 1024 MiB by default. It frees idle
buffers to fit a new one, and makes a buffer it cannot fit for its one call
alone. The echo service draws on it, and W3 moves 256 MiB 27% faster on
`ofi+tcp` and 30% faster on shared memory than with a buffer allocated per
call, about Mercury's own rate. The pool is internal for now, since only C
handlers inside libdefw2 pull payloads into buffers of their own.

## Events and Completion Notification

QFw's execution API prefers notification and keeps completion-queue reads as
the fallback. v2 supports both.

**Pull.** `read_cq` and `peek_cq` are typed RPCs. They need nothing new.

**Push.** A caller that wants notifications creates an event sink. A sink is
a provider on the caller's own Margo instance, so the caller's runtime
listens, and it serves one RPC, `defw2.event.deliver`. The caller passes the
sink's address, its provider identifier and a tag of its own in
`register_event_notification`. The service keeps its registrations and
decides which events match them, as v1's QPM does, and sends each event
through a publisher.

`register_event_notification` is a typed QPM method. Its request carries
the reservation and token every QPM call carries, the target, which is the
sink's address and provider and the caller's tag, the caller's own type for
the events, and `extra` for the rest, such as QFw's filters. It answers with
a decision. The provider refuses a target with no address, or one on the
directory's provider, before the service sees it. A registration lasts until
a delivery to its sink fails, as v1's lasted until a `put` failed, so a
caller ends one by destroying its sink. QFw has no call that ends one.

A publisher copies the event and returns at once, so the service's own
thread never waits on the network. It delivers from an execution stream it
adds to Margo for itself: to every target at once, each target's events in
order, and each delivery within a time limit. A sink acknowledges an event
when it has queued it, before anything reads it, so a slow consumer costs
only itself. A delivery that fails drops whatever waits for that target and
fails the next publish to it, and the service drops the registration, as v1
dropped one whose call failed. Delivery is at most once, and the completion
queue remains the recovery path, which is the QFw requirement.

v1 delivered events differently, and openQSE/QFw#64 records what it cost. A
v1 service delivered an event by calling `put` on the client's event object,
an ordinary remote method call that waited for the client's answer. It
called each client in turn, and the event carried the whole completion,
statevector included, as YAML text. For 20 qubits that is a 40 MiB message,
so one client decoding it held up the events of every client behind it.
v2's completion event carries the task record `read_cq` answers with, except
that it describes the statevector rather than carrying it. A caller that
wants the statevector lends `read_cq` or `peek_cq` a buffer of the size the
description gives, which is the result path the typed API already has.

```mermaid
sequenceDiagram
    autonumber
    participant App as Application
    participant Sink as Sink in the application
    participant QPM as QPM service
    participant Pub as Publisher in the QPM

    App->>Sink: defw2_event_sink_create, accept QPM events
    App->>QPM: register_event_notification(sink, provider, tag)
    App->>QPM: async_run(...)
    QPM-->>App: circuit_id
    Note over QPM: task completes and its completion is queued
    QPM->>Pub: publish the completion, which returns at once
    Pub->>Sink: defw2.event.deliver(task record)
    Sink-->>Pub: queued
    Sink->>App: callback on the sink's thread, or next for Python
    App->>QPM: read_cq(circuit_id) with a buffer, for the statevector
```

One RPC carries every API's events. Its request is an envelope, which names
the API and the event, followed by the payload as that API's own wire
structure. A sink decodes only the kinds its owner accepted, and refuses any
other before allocating anything for it, so a payload is as checked as any
typed answer.

**Directory events.** The directory publishes through the same mechanism.
A caller subscribes a sink with `subscribe`, narrowed by `service_id` or
`service_type` if it likes, and the directory sends it `SERVICE_CONNECTED`
when a matching record becomes `UP`, by registering or by its heartbeat
resuming, and `SERVICE_DISCONNECTED` when one stops being `UP`, by
deregistering or timing out. Those are v1's names, and they are the event's
type. Each event carries the reason and the record as the directory then
holds it, so a client following a restarted QPM gets its new address and
generation without resolving again. The store hands each change to the
publisher under its own lock, so a subscriber hears of the changes in the
order the directory made them. A subscription lasts until `unsubscribe` or
until a delivery to its sink fails, and it lives in the directory's memory,
so a restarted directory has none. Each event's source is the directory's
runtime, which is how a subscriber notices a new directory and subscribes
again.

For a C caller the callback runs on the sink's own thread, never on a Margo
handler thread, so the caller may block. A Python caller takes events with
`EventSink.next`, or by iterating the sink, which wait in
`defw2_event_sink_next` with the interpreter lock released, as a Python
service takes calls from its queue. A Python service publishes with
`EventPublisher.publish`, which raises `TargetGone` when the registration
should go.

`defw2.compat` gives v1 code these events unchanged, as the Python section
describes. Every compat process listens and serves one sink. A v1 QPM keeps
a client's registration as the event object it makes from the endpoint the
client gave, which is that sink, and its `put` publishes the completion and
returns at once. So QFw's QPM, which calls `put` on each client in turn,
stops waiting on any of them without a line of it changing, which is the
fix #64 asks for. Delivery is at most once, so a slow sweep of each
client's own tasks peeks for any completion whose event never came, and the
completion queue really is the fallback.

## Language Bindings

### C

C is the native surface. The public headers are the contract, `libdefw2` is
the implementation, and there is no generated code in the caller's build.
Clients call typed stubs. Services implement handler functions and register
them in an operations table per API.

```c
static void on_is_ready(defw2_call_t *call,
                        const defw2_qpm_is_ready_in_t *in,
                        defw2_qpm_is_ready_out_t *out)
{
    out->status = defw2_status_ok();
    out->ready = qpm_ready();
}

defw2_service_t *svc;
defw2_service_create(rt, "qpm-iqm-ornl", "qfw.qpm", &svc);
defw2_service_bind(svc, DEFW2_API_QPM_CONTROL,
                   &(defw2_qpm_control_ops_t){ .is_ready = on_is_ready, ... });
defw2_service_register(svc, &selector);   /* registers, starts heartbeats */
defw2_service_run(svc);                   /* margo_wait_for_finalize */
```

Handlers run on Margo's handler pool. A handler that needs to block on a
provider call may do so, because the progress loop runs on its own
execution stream. Handlers must not call back into a foreign runtime, which
is the rule the Python binding exists to enforce.

### Python

The binding is a thin package, `defw2`, built with cffi over the public C
headers. It contains no networking, no encoding and no lifecycle logic of its
own. It exists to expose the C API idiomatically and to keep the interpreter
away from Margo threads.

**The GIL rule.** No Margo thread ever executes Python. On the client side,
every C call releases the GIL for its duration, so a blocking forward does
not stall other Python threads. On the service side, the C host decodes a
request on a handler thread, places it on a queue, and parks the handler on
an Argobots eventual. A Python thread inside the binding blocks in
`defw2_service_next_call`, with the GIL released, receives the decoded call,
invokes the Python method with plain Python values, and returns the result
through `defw2_service_respond`, which wakes the parked handler. Python
executes on Python threads. Margo executes on Margo threads. The queue is the
only thing they share.

```mermaid
sequenceDiagram
    autonumber
    participant Cli as C or Python client
    participant Margo as Margo handler thread (C)
    participant Q as Call queue (C)
    participant Py as Python service thread

    Cli->>Margo: typed or document RPC
    Margo->>Margo: decode, validate, start timer
    Margo->>Q: enqueue call, park on eventual
    Py->>Q: defw2_service_next_call() (GIL released)
    Q-->>Py: call handle + Python values
    Py->>Py: invoke service method
    Py->>Q: defw2_service_respond(handle, result)
    Q-->>Margo: eventual set
    Margo-->>Cli: response
```

The cost is one thread hand-off per call in a Python service. The benchmark
measures it. The benefit is that the PyMargo deadlock the Mochi documentation
warns about cannot occur, because the two runtimes never wait on each other's
locks.

**Client API.**

```python
import defw2

rt = defw2.Runtime()
record = defw2.Directory(rt).resolve(service_type="qfw.qpm",
                                     resource="IQM-20q")[0]
qpm = defw2.QPM.from_record(rt, record)
job = qpm.async_run(qasm, num_qubits=5, num_shots=1024,
                    reservation_id=rid, token=token)
result = qpm.read_cq(cid=job.cid, reservation_id=rid)
```

Typed methods are bound one to one, through the same C stubs a C caller
uses. Anything else goes as a document, with `qpm.document(api, method,
request)`: a dict of named arguments in, and the service's JSON out. A
service answers documents through its handler's `document()`, and only
there, so a caller cannot reach the handler's other methods by naming
them. Any Python thread may call: the runtime keeps Margo's progress
loop on its own execution stream, so a thread Argobots has never seen can
wait on a reply, which the tests do with eight threads sharing one client.

**Service API.**

```python
class QPM:
    def is_ready(self, request): ...           # request.reservation_id, .token
    def async_run(self, request): ...          # .circuit, .num_qubits, .extra
        return {"outcome": "ACCEPTED", "cid": cid, "qtask_id": qtask}

host = defw2.ServiceHost.from_environment("qpm-iqm-ornl", "qfw.qpm",
                                          apis=defw2.QPM_APIS,
                                          selector=selector)
host.serve(QPM())
```

Each API is served on its own provider with its own queue and workers, so a
QPM answers `is_ready` while its execution queue is backed up. Measured with
one execution worker and a 2.5 second backlog of `async_run` calls,
`is_ready` answered in 1.6 ms at worst. A typed call reaches Python as the C
request structure read into plain values, and the dictionary a method
returns is written straight into the C answer, so nothing is encoded between
the two languages.

**Running v1 code on v2.** QFw's QPM services and its Qiskit backend are v1
Python. They import `defw`, `defw_remote`, `api_events` and the rest, and the
QPM classes answer v1 calls with dictionaries. They run on v2 unchanged,
through `defw2.compat` and a launcher, `defw2-python`, which plays the part
v1's `defw-python` did:

```bash
defw2-python script.py ARGS              # a v1 client, such as an application
defw2-python --serve svc_fake_iqm_qpm    # a v1 service module
```

The launcher makes the v1 module names importable before the script or the
service module loads, from three places. Five are compat's own, because they
are v1's runtime: `defw` (the process as `defw.me`, the directory as
`defw.dirsvc`, and `connect_to_binding`), `defw_remote`, `defw_app_util`,
`defw_workers` and `cdefw_global`. Eight are v1's own modules, loaded
unchanged from the v1 tree, because none of them touches the v1 runtime:
`api_events`, `defw_cmd`, `defw_common_def`, `defw_event_baseapi`,
`defw_exception`, `defw_trace`, `defw_util` and `svc_launcher`. So a v1
exception on v2 is v1's own class, and v1's logging works as it did. Every
other v1 name fails to import, with an error that says so. It has to be
refused rather than left to the path, because QFw's environment puts v1's
`infra` directory on `PYTHONPATH`, where v1's `defw` would start the v1
runtime.

On the service side, `--serve` loads the module as v1 did, calls its
`initialize()`, and serves its class through `QPMAdapter`, a `ServiceHost`
handler that turns each typed call back into the v1 call, and the
dictionary the v1 method returns into the typed answer. The module
registers itself through `defw.dirsvc`, as QFw's QPMs do. On the calling
side, `defw.connect_to_binding` returns QFw's own API classes, such as
`QPMExecution`, built on compat's `BaseRemote`. The module and the class
come from a directory record, so it imports the module only from the
directories `DEFW_EXTERNAL_SERVICE_APIS_PATH` names, where QFw's API modules
are, and makes only a `BaseRemote` from it. A call to one of the
sixteen typed QPM methods goes over the typed APIs, with its arguments
taken by the names the API class declares. Any other method goes as a
document to the API of the binding the object was connected through, with
the arguments the caller passed. `QPMAdapter` calls it on the v1 QPM only
when the v1 API class for that API declares it.

A v1 service need not be a QPM. `--serve` tells a QPM from its class, one
that runs circuits, without making an object of it. Any other service is
asked for its advertisement, and each binding it names becomes an API of
documents alone, `<service type>.<binding name>`, on a provider of its
own. The service registers under its own type. The client finds the API
and its provider in the directory record, as it finds a QPM's. QFw's MPI
smoke service is one.

A v1 dictionary crosses the typed APIs unchanged. A value moves into a typed
field only when the trip back gives the same value: a string that is not
empty, an integer from 1 to 2^64 - 1, or True. An empty string, a zero, a
False, a None or a float stays in `extra` under its own key. So a v1 caller
gets back the dictionary the service returned, key for key, and a v2 caller
still finds what it branches on in the typed fields. A circuit moves into
the request's circuit bytes, so base64 QPY travels as its bytes. A
statevector moves into the bulk result. Each leaves a stub where it was, so
the far side puts it back in the same place and the same encoding. A
base64+zlib statevector encoded again on the same zlib is the payload the
service made, byte for byte. `read_cq` peeks first, so a completion whose
statevector does not fit the buffer the caller lent stays queued for the
retry the typed API promises, where v1's `read_cq` would have consumed it.

A v1 exception fails the call with a status category, and the message names
the class, so the caller gets the same class back: a DEFw exception or a
Python built-in one by name, and any other class as `DEFwRemoteError`
naming it. Each call carries the caller's trace context from v1's
`defw_trace` hooks, and the adapter runs the v1 method inside it, through
`defw2_call_traceparent`, so QFw's own spans stay in one trace across the
hop, as they did on v1.

v1's events are v2's. Every compat process listens, as every v1 process
did, and binds its host's name unless its environment names an address, so
a QPM on another node can reach it. A v1 client's
`register_event_notification` registers the process's one sink with the
QPM, under the caller's `class_id` as its tag and its event type as JSON,
so the type reaches QFw's QPM as itself. A completion arrives as v1's
`Event` on the caller's own queue. Its statevector is fetched from the
completion queue first, since v1's event carried it, which leaves the
completion queued, as v1's push did. A slow sweep, every five seconds by
default, recovers a completion whose event was lost, and a completion that
both find reaches the queue once. Directory events arrive the same way, as
v1's dictionaries, with the v1 record when a service connects.

Two things are emulated. v1 told a process when its link to the directory
came and went, and QFw's lifecycle binding follows a restarted directory by
those peer events. v2 has no links, so compat asks the directory for its
runtime ID every two seconds while something listens, and makes
`PEER_LOST` when it stops answering or is another runtime and `PEER_READY`
when it answers again. Each question has two seconds to be answered,
because over `ofi+tcp` a call to a process that has gone fails only when
its time is up. And v1's directory records: registering keeps the
v1 record's fields as JSON in a `v1_record` property, beside the typed
selector and string properties a v2 client resolves by, and
`resolve_services` rebuilds the v1 record from it and matches with v1's
rules.

The differences that remain are JSON's. A tuple arrives as a list, a key
that is not a string arrives as a string, and a value JSON cannot carry
fails the call rather than being dropped. `defw2_compat_smoke` serves a v1
QPM written against v1 alone, calls it from a v1 client, and compares every
answer and every exception with what a v1 caller got from the same calls,
and every directory answer with v1's own directory code given the same
record. QFw's fake IQM QPM, its reservation driver and
`test_qiskit_simple.py` also ran this way, unmodified, outside Slurm.

### C++

A header-only wrapper over the C API is enough for CUDA-Q and other C++
callers in the prototype. Thallium remains an option later, but it binds to
Margo directly and would bypass the directory and status model, so it is not
the recommended path.

## Profiling and the v1 Comparison

Profiling is a first-class component, built in phase 0 and switched on for
every benchmark run. Its vocabulary is the QFw benchmarking design's. QFw's
extractor for that vocabulary, `qfw_bench_extract`, does not exist yet, so
the comparison is made by `src2/bench/defw_bench_compare.py`, which joins
the summary reports that the v1 and v2 harnesses both write.

### What is recorded

| Source | Records | How enabled |
| --- | --- | --- |
| Margo monitor | Per-RPC count, elapsed time and the calling RPC, one `stats.json` per process beside the spans | `DEFW2_MARGO_MONITOR=1` together with `DEFW2_PROFILE=1`. Off by default, see below |
| `libdefw2` spans | One `qfw.transport.rpc` span per forward with `qfw.rpc.api`, `qfw.rpc.method`, `qfw.transport.kind` (`ofi+tcp`, `ofi+cxi`, `na+sm`), request bytes, response bytes, bulk bytes, status category, and the tier | `DEFW2_PROFILE=1` |
| `libdefw2` server timings | Decode time, queue wait for Python services, handler time, encode time, as span events on the server span | `DEFW2_PROFILE=1` |
| `libdefw2` metrics | `qfw.transport.rpc.duration` and `qfw.transport.rpc.bytes` histograms labelled by `qfw.transport.kind` and tier | `DEFW2_PROFILE=1` |
| Process metrics | CPU time and maximum resident set at exit, from `getrusage` | always |

This table first named Margo's breadcrumb profiler and its diagnostics,
switched on by `enable_profiling` and `enable_diagnostics` in the Margo JSON
or by `MARGO_ENABLE_PROFILING` and `MARGO_ENABLE_DIAGNOSTICS`. Margo 0.24
removed both. None of those names appears in the Margo 0.24.4 library, and
neither does `margo_profile_dump`. Per-RPC statistics now come from Margo's
monitor. The runtime installs it only on request. Before Margo 0.24.3 the
default monitor read freed memory under concurrent load and took a service
down (`mochi-hpc/mochi-margo` issue #322), and a site may still have an
older Margo. The `libdefw2` spans cover the same ground without it.

Every RPC header carries the W3C `traceparent` the caller supplies, so v2
spans join QFw's Phase 1 benchmarking traces the way v1's do, following
`openQSE/DEFw` pull request #17, which added trace-context propagation across
the v1 RPC boundary.

All four sources land in the same place. The comparison comes from
`defw_bench_compare.py` until QFw's extractor exists.

```mermaid
flowchart LR
    A["libdefw2 spans<br/>per RPC round trip"]
    B["libdefw2 metrics<br/>duration and byte histograms"]
    M["Margo monitor, opt-in<br/>per-RPC count, time, call path"]
    R["getrusage<br/>CPU time and peak memory"]
    F[("OTLP JSON files<br/>node-local, under DEFW_LOG_DIR")]
    X["defw_bench_compare.py<br/>qfw_bench_extract later"]
    Rep["Comparison report<br/>v1 against v2"]

    A --> F
    B --> F
    M --> F
    R --> F
    F --> X --> Rep

    classDef sink fill:#f6e7d8,stroke:#9a6a12,color:#3b2a08
    classDef out fill:#e4efe8,stroke:#2f7a57,color:#123326
    class F sink
    class Rep out
```

### Two rules from the benchmarking design

**Flag-guarded, not sampled.** The transport span call sites compile to a
test of one global flag when profiling is off. A sampled-out span is not
free, and at fabric latencies it would tax the quantity under measurement.

**Node-local export.** Each process writes OTLP JSON files under
`DEFW_LOG_DIR`, the benchmarking design's profile 1, using a small writer in
C with no external dependency. They follow that profile so that QFw's
extractor can read them unchanged once it exists.

### Timestamps

Per-process durations use the monotonic clock. Cross-process alignment uses
the wall clock and inherits its synchronisation quality. The comparison
therefore leans on quantities that need no alignment: client round-trip
time, server handler time, and their difference, which is transport plus
queueing. Those three numbers per RPC are the per-hop breakdown.

### Workloads

The same workloads run against v1 and v2, in the same container, on the same
providers.

| ID | Workload | v1 form | v2 form | What it isolates |
| --- | --- | --- | --- | --- |
| W1 | Echo, 64 byte payload, 10,000 calls | Python client, `svc_test_echo` | C client and Python client, echo service | Per-call framework cost |
| W2 | Echo, 4 KiB payload | same | same | Encoding cost |
| W3 | Bulk echo, 1 MiB, 16 MiB, 256 MiB | Python, transparent attachments | C and Python, bulk descriptors | Bulk bandwidth and registration cost |
| W4 | Directory resolve, 1,000 calls | Python resolver | C and Python resolve | Control-plane latency |
| W5 | `async_run` plus `read_cq` with a fixed QASM string against the fake IQM QPM | `qfw_fake_iqm_stress.sh` | same service through the adapter | End-to-end framework overhead, `qfw.app.job` minus backend time |
| W6 | Statevector return, 20 qubits, 16 MiB | simulator QPM with `return_statevector` | same | Result bulk path |
| W7 | `qfw_mpi_smoke.sh` and `qfw_qiskit_simple.sh` | as is | through the compatibility shim | No regression at the application level |

Providers: `ofi+tcp` and `na+sm` for v2 against tcp, OFI tcp and sm2 for
v1. Clients: C where v2 allows it, Python for both. Each run records the
provider, the library versions, the container image and the Slurm job in the
report's environment block.

### Metrics compared

| Metric | Source | Why it matters |
| --- | --- | --- |
| Round-trip latency p50 and p99 per workload | client spans | The headline for C callers |
| Calls per second at one and eight concurrent clients | client spans | Handler concurrency versus the v1 single worker thread |
| Bulk bandwidth | W3 and W6 | Whether the bulk path reaches the fabric's rate |
| CPU microseconds per call, client and server | `getrusage` deltas | The cost that scales with load |
| Peak resident set | `getrusage` | Memory footprint of the runtime |
| Wire bytes per call | v2's client spans, v1's own count of its messages | Encoding efficiency |
| Framework overhead per job | W5, `qfw.app.job` minus backend | The headline number tracked by `openQSE/QFw` issue #49, QFw performance optimization |
| Lines of code owned by DEFw | repository | Maintenance cost proxy |
| Lines of upstream code relied on | dependency manifests | The leverage being bought |
| Test count and CI time | repository | Verification cost |

## Configuration and Deployment

### Environment contract

QFw's launcher in `setup/qfw_runtime/commands.py` starts DEFw processes with
an allow-listed environment. v2 reads the same names where they still apply
and adds a small `DEFW2_` set.

| Variable | v1 | v2 |
| --- | --- | --- |
| `DEFW_AGENT_NAME`, `DEFW_AGENT_TYPE` | Role and name | Same meaning. Type selects client, service or dirsvc mode. |
| `DEFW_PARENT_HOSTNAME`, `DEFW_PARENT_PORT`, `DEFW_PARENT_ADDR`, `DEFW_PARENT_NAME` | Directory location | Composed into `ofi+tcp://host:port` when `DEFW2_DIRSVC` is unset. |
| `DEFW_LISTEN_PORT` | TCP listen port | Appended to the address string for `ofi+tcp`. Ignored for other providers. |
| `DEFW_LOG_DIR`, `DEFW_LOG_LEVEL` | Logging | Same. Profiling files land under `DEFW_LOG_DIR`. |
| `DEFW_DISABLE_DIRSVC` | Skip directory | Same. |
| `DEFW_SHELL_TYPE`, `DEFW_TELNET_PORT`, `DEFW_LOAD_NO_INIT`, `DEFW_ONLY_LOAD_MODULE`, `DEFW_PY_LOGLEVEL`, `DEFW_CONFIG_PATH` | Embedded Python behaviour | Not used. There is no embedded interpreter. |
| `DEFW2_ADDRESS` | | Margo address string, default `ofi+tcp://`. `ofi+cxi://` on Slingshot, `na+sm://` for single-node tests. |
| `DEFW2_DIRSVC` | | Directory address string or path to its address file. |
| `DEFW2_MARGO_CONFIG` | | Path to the Margo JSON configuration. A built-in default is used when unset. |
| `DEFW2_PROFILE` | | `1` turns on spans and metrics. |
| `DEFW2_MARGO_MONITOR` | | `1` also installs Margo's monitor while profiling is on. Off by default, see Profiling and the v1 Comparison. |
| `DEFW2_RPC_THREADS` | | Handler execution streams. A server gets two when it is unset. |
| `DEFW2_PROGRESS_SPINDOWN_MS` | | How long Margo's progress loop spins after it has handled something. A server spins for 0 ms when it is unset, and a client keeps Margo's default. |
| `DEFW2_BULK_POOL_MIB` | | The most memory, in MiB, a runtime keeps in registered bulk buffers to lend again, lent or idle. 1024 when unset, and 0 keeps none. |
| `DEFW2_HEARTBEAT_MS`, `DEFW2_HEARTBEAT_TIMEOUT_MS` | | Liveness intervals. |

The launcher gains the `DEFW2_` names in its allow list and a per-role switch
that picks the v1 or v2 executable. Nothing else in QFw's setup changes for
the prototype.

### Margo configuration

```json
{
  "mercury": { "address": "ofi+tcp://", "listening": true, "auto_sm": true },
  "argobots": {
    "pools": [
      { "name": "progress", "kind": "fifo_wait", "access": "mpmc" },
      { "name": "handlers", "kind": "fifo_wait", "access": "mpmc" }
    ],
    "xstreams": [
      { "name": "progress_es", "scheduler": { "pools": ["progress"] } },
      { "name": "handler_es_0", "scheduler": { "pools": ["handlers"] } },
      { "name": "handler_es_1", "scheduler": { "pools": ["handlers"] } }
    ]
  },
  "progress_pool": "progress",
  "rpc_pool": "handlers"
}
```

The runtime's built-in configuration is shorter: a progress thread and
`DEFW2_RPC_THREADS` handler streams, plus Margo's monitor when
`DEFW2_MARGO_MONITOR` asks for it. A site that wants explicit pools like
these supplies the file through `DEFW2_MARGO_CONFIG`, without rebuilding.

A server's progress loop does not spin, unless
`DEFW2_PROGRESS_SPINDOWN_MS` says to. Margo spins for 10 ms after any
handler by default, which shortens a call that comes right after another.
A process that listens has handlers often enough to spin all the time, and
in Phase 3 that held a CPU in every QPM and in every client taking events. A
client, which handles only the answers to its own calls, keeps Margo's
default.

### Container

The QFw-SLURM-Cluster image builds libfabric from source into
`/opt/qfw/libfabric`. v2 adds the Mochi stack the same way into
`/opt/qfw/mochi`, pinned to the versions in Appendix B, with Mercury
configured for the OFI and shared-memory plugins and the bundled Boost
preprocessor headers. Mercury's `hg_rate`, `hg_bw_read` and `hg_bw_write`
benchmarks are installed with it, since the success criteria compare against
them. `module load libfabric mochi` puts the stack on the compiler, pkg-config
and CMake paths. Sites with Spack use the `mochi-margo` package instead.
`pkg-config` finds either.

## Coexistence and Migration

v1 and v2 do not share a wire, a port or a directory, so they can run in the
same container and the same Slurm allocation. QFw switches one role at a
time.

| Step | Change | Proof |
| --- | --- | --- |
| 1 | `defw2-dirsvc` replaces the v1 directory for a test profile | C and Python clients resolve the echo service |
| 2 | The fake IQM QPM runs under `defw2.ServiceHost` with the adapter | W5 passes from a C client and a Python client |
| 3 | The Qiskit backend runs unchanged under `defw2-python` | W7 passes unchanged at the application level |
| 4 | The SPANK plugin links `libdefw2` and calls admission RPCs directly | The QSGP gateway and its protocol are deleted |
| 5 | Remaining Python services move to the host | v1 is no longer started by any QFw profile |
| 6 | `src/` is retired | One DEFw again |

```mermaid
flowchart LR
    subgraph Proto["Inside the prototype"]
        direction TB
        S1["1 Directory<br/>defw2-dirsvc"]
        S2["2 QPM service<br/>on the v2 host"]
        S3["3 Qiskit backend<br/>unchanged, under defw2-python"]
        S1 --> S2 --> S3
    end
    G{{"Go or no-go<br/>decision"}}
    subgraph After["After a go"]
        direction TB
        S4["4 SPANK plugin links libdefw2,<br/>gateway and QSGP deleted"]
        S5["5 Remaining Python<br/>services move"]
        S6["6 Retire src/"]
        S4 --> S5 --> S6
    end
    S3 --> G --> S4

    classDef gate fill:#f6e7d8,stroke:#9a6a12,color:#3b2a08
    class G gate
```

Steps 1 to 3 are inside the prototype. Steps 4 to 6 follow the go decision.
Step 4 is the concrete payoff that motivated the work and it is scheduled
first after the decision for that reason.

## Security

v2 removes the code-execution surface. Typed decoding constructs only the
declared structures. C never parses a document, and Python's `json` builds
dicts, lists, strings and numbers and nothing else. A document's method is
an identifier, and reaches a Python service only through its handler's
`document()`. Every handler validates counts, lengths, bulk sizes and
reservation context before it uses a payload. That is what requirement
CWIRE-008 of Amir's C-centric requirements asks of a server before it
invokes an implementation.

Mercury's own decoders are not enough for that, which building the QPM tier
showed. At 2.4.1 the string decoder allocates whatever length a message
claims before checking that the bytes are there, and when they are not,
Mercury grows its buffer and copies uninitialised memory into the string
rather than failing. It never checks for the terminator either, so a sender
that leaves the NUL off hands the receiver a string that `strlen` reads
straight past. The bulk-handle decoder reserves a claimed size the same way.
v2 therefore carries every string, counted payload, tensor shape and lent
buffer through procs of its own, which refuse a length beyond the field's
bound or beyond the bytes actually received, and a string whose last byte
is not its only NUL, before anything reads it. A provider also checks its
own answer before encoding it, so an answer too large for the wire becomes a
provider failure rather than a reply that never arrives.

A request that fails to decode part way is answered with the
invalid-argument category, and what it decoded before failing is freed.
Mercury's `HG_Free_input` would free it, but it also releases a reference on
the handle that only a successful decode takes, and Mercury then recycles the
handle while the handler still holds it. v2 walks the fields with a proc of
its own instead. Both properties are tested against a live provider with
hostile requests, and the absence of a leak is measured across a thousand of
them rather than left to the leak sanitizer, which cannot see it: the decoded
structure lives on a handler stack that Argobots keeps pooled, so a stale
pointer to the stranded string survives and counts as a reference.

One path loaded code a peer chose. v1's `connect_to_binding` imports the
module a directory record names and instantiates the class the record names,
so whoever can register in the directory chooses what a client imports.
compat's version imports a module only from the directories
`DEFW_EXTERNAL_SERVICE_APIS_PATH` names, where v1 API modules come from and
QFw installs its own, and instantiates only a `BaseRemote` class in it. A
record that names a module anywhere else fails the connect with a
`DEFwError` before the module is imported. One that names any other class
fails before the class is called.

Authentication is not in the prototype. The RPC header has room for a token
and the status model has a category for authorization failure, so the QFw
authentication milestone can land in v2 without a wire change. Until then v2
has the same trust posture as v1 and the SPANK path keeps MUNGE at its own
boundary.

## Relationship to the C-Centric Requirements

The proposal keeps the intent of Amir's `docs/requirements-c.md` and changes
the order of work. That document carries 65 numbered requirements in six
families, each identified by an identifier prefix: `CAPI` for the C service
interface, `CGEN` for the Clang-based code generator, `CTYPE` for the RPC-safe
C type library, `CWIRE` for the wire format, `CBIND` for runtime and
language-binding behaviour, and `CVAL` for compatibility and validation. The
table records what each family asks for and where it lands in v2.

| Requirements | What they ask for | Disposition in v2 |
| --- | --- | --- |
| CAPI-001 to CAPI-006, CAPI-010, CAPI-011 | Service interfaces authored as C headers with no separate IDL, a stable C ABI other languages wrap, RPC mechanics hidden from callers, and APIs organised by category | Met by the public C headers, typed request and response structures, and API categories as Mercury providers. The header is authored by hand rather than parsed by a generator. |
| CAPI-007 | The dynamic Python RPC path may coexist for experimental or untyped services and must not define the stable contract | Met by the document tier, which is that dynamic path in v2 form. |
| CAPI-008, CAPI-009 | Method identity derived by the generator from the header and build configuration rather than written by the developer | Deferred with the generator. Method identity is the Mercury RPC name plus the API version. |
| CGEN-001 to CGEN-008 | A generator that consumes the Clang abstract syntax tree and emits stubs, dispatchers, wire code, metadata and bindings deterministically | Deferred. If the typed method count outgrows hand-written proc definitions, a generator can emit `MERCURY_GEN_PROC` definitions and the Python adapter from one source. |
| CTYPE-001 to CTYPE-018 | Fixed-width scalars, counted array views, explicit ownership and lifetime, optional values with presence, tensor descriptors, bulk regions and typed remote handles | Met in substance by the proc definitions, counted lists, explicit presence flags, bulk descriptors carrying element type and shape, and generated free functions. The type library names differ from those proposed. |
| CWIRE-001 to CWIRE-005, CWIRE-008 to CWIRE-011 | A wire private to the runtime, no pointers on it, large values on a bulk path, and server-side validation of every length, count and offset | Met. The wire is Mercury's encoding, private to DEFw, with bulk outside the control message and scatter-gather segments below the public API. |
| CWIRE-006, CWIRE-007 | Compatibility verified before a method is invoked, and a structured error rather than a best-effort read on mismatch | Met by API version checks at registration and in every RPC header, without a separate fingerprint mechanism in the prototype. |
| CBIND-001 to CBIND-008 | Directory bootstrap in the client runtime, identical semantics across languages, handles rather than callbacks for asynchronous work, timeouts and cancellation, and one transport contract | Met. Directory resolution in the runtime, shared status model, the Python binding, event sinks and job identifiers instead of callbacks, Margo timeouts and cancellation, and local release functions. |
| CVAL-001 to CVAL-009 | Stable identifiers, round-trip and fuzz tests, cross-language and cross-transport conformance, and a benchmarked gate before full adoption | Met by the profiling design and the comparison plan. The benchmark compares against DEFw v1 rather than gRPC, because the requirements document's own evaluation already excludes gRPC on transport and bulk grounds. |

## Risks and Open Questions

| Risk or question | Assessment | Plan |
| --- | --- | --- |
| Python services stall the progress loop | The Mochi documentation warns about it for PyMargo. v2 never runs Python on Margo threads. | Phase 0 measures W1 and W5 with a Python service under eight concurrent clients. A stall or a deadlock fails the phase. |
| Hand-off cost for Python services | One queue hop per call. | Measured in W1. If it dominates, batch dequeue and a dedicated Python thread per provider are the mitigations. |
| Address bootstrap on non-IP providers | cxi addresses cannot be composed from host and port. | Address file plus `DEFW2_DIRSVC`. Same pattern as Bedrock. |
| One plugin per instance | A cxi-only service cannot reach a tcp-only directory. | One plugin per deployment. A second Margo instance for the directory path if a site ever needs mixing. |
| Byte order | Mercury encodes natively by default. x86_64 and aarch64 agree. | Enable XDR at build time if a mixed-endian deployment ever exists. Checksums are a Mercury option if wanted. |
| Directory durability | In-memory state loses records on a directory restart. | Open. The QFw design's generation model tolerates it. SQLite can be added behind the same interface. |
| Dependency footprint | Four libraries in the container and on sites. | Source build in the Dockerfile, Spack elsewhere. Versions pinned. |
| Mercury and Margo API drift | Both release often. | Pin exact versions, upgrade deliberately, keep the Mochi usage behind `src2/core` and `src2/rpc`. |
| Flock has no license file | Group membership would have been convenient. | Not used. Heartbeats are DEFw's own. |
| Binding technology | cffi is proposed. v1 uses SWIG and the QFw design invests in SWIG typemaps. | Open for review. The C API is designed so either works. |
| Document tier encoding | CBOR was proposed. | JSON, chosen in Phase 3, because Phase 2 chose it for `extra` and C never parses a document. |
| Slingshot access | Phase 2 of the v1 plan never had a system to test on. | The go decision should name the system and the window. |
| Bitmask property matching in the directory | v1 hard-codes it for `qpm_type` and `qpm_capabilities`, and matches every other property on equality. Those two names are the only QPM vocabulary left in the directory after `openQSE/DEFw` #20. | Replace the special case with a generic filter whose bitmask property names come from the caller. Offered to Amir as a follow-up, no answer yet. |
| Where v2 lives long term | `src2/` in DEFw is proposed for the prototype. | A separate repository is a possible outcome of the go decision, not a starting condition. |

## Phased Plan

Phases are ordered so that each one ends in a measurement or a demonstration
rather than in a milestone date. A phase is done when its exit criterion is
met.

| Phase | Scope | Exit criterion |
| --- | --- | --- |
| 0. Foundation | Mochi stack in the container. `src2/` skeleton, CMake option, `libdefw2` init and finalize, echo service in C, C and Python echo clients, profiling spans and OTLP export, `defw2-bench`. | W1 to W3 produce reports for v2 and v1 on `ofi+tcp` and `na+sm`. A Python echo service holds under eight concurrent clients with no stall. |
| 1. Directory | `defw2-dirsvc`, registration, heartbeats, generations, resolve, binding cache, address bootstrap. | W4 reports. A killed service is `TIMED_OUT` within the timeout and its restart gets a new generation. |
| 2. QPM hot path | Typed control, admission and execution RPCs. Bulk descriptors and result buffers. `ServiceHost` and the QPM adapter. `defw2.compat`. | W5 and W6 from C and Python. W7 unchanged at the application level. |
| 3. Events and comparison | Event sinks and reverse RPC. The document tier, for the QPM methods v2 has not typed. Full comparison campaign, both versions, all workloads, all providers. Comparison report. | The report exists and the success criteria are evaluated. |
| 4. Decision | Review with Amir and interested parties. | Go, no-go, or go with changes. |
| After go | SPANK plugin on `libdefw2`, QSGP retired. Slingshot measurement. Remaining services. Generator only if the method count justifies it. | |

Phase 0's exit criterion was met on 29 September 2026. See Phase 0 Results.
Phase 1's was met on 30 September 2026. See Phase 1 Results.
Phase 2's was met on 3 October 2026. See Phase 2 Results.
Phase 3's was met on 5 October 2026. See Phase 3 Results.

## Success Criteria

The prototype succeeds if the comparison report shows all of the following.
The targets are judgments set before measurement so the evaluation is not
fitted to the result.

| Criterion | Target |
| --- | --- |
| Small RPC round trip, C client, `ofi+tcp` | At most one tenth of v1's Python round trip on the same provider |
| Small RPC round trip, Python client through the binding | At most one half of v1 |
| Small RPC round trip, Python service, C client | At most one half of v1 |
| Throughput at eight concurrent clients | At least four times v1 |
| Bulk bandwidth, 16 MiB and above | At least eighty percent of Mercury's own bulk benchmark on the same provider |
| Framework overhead per job in W5 | At most one half of v1 |
| Unsafe deserialization on any path | None |
| Application-level regressions in W7 | None |
| DEFw-owned lines of code for equivalent function | Fewer than v1's C and Python combined |
| C caller experience | The SPANK reserve and release flow expressed in under one hundred lines of C against the public headers |

A result that meets the performance targets but fails the Python service
criterion is a no-go, because QFw's services are Python for the foreseeable
future.

## Phase 0 Results

Phase 0's exit criterion is met. These results were measured on 29 September
2026.

**How it was measured.** The QFw-SLURM-Cluster image, built from its
`defw2-prototype` branch, ran one container with a compute node's limits of
4 CPUs and 6 GiB. v1 is DEFw `master` at `f2da31b`, which includes
`openQSE/DEFw` #24. Without that change v1 drops the first RPC it receives
over OFI, and the benchmark's echo service never registers. v2 is
`defw2-prototype` at `4a940a7`. For each workload the five configurations ran
back to back: v1 on tcp, `ofi+tcp` and `sm2`, and v2 on `ofi+tcp` and
`na+sm`. Each v2 run is set against v1 on the same provider. v1 cannot use
Mercury's `na+sm`, so the shared-memory pair is `na+sm` against v1's `sm2`.
Clients and services are C unless a row says otherwise, and profiling was on
in every run.

**Round trip and throughput.** Latency is the client's p50 round trip.
Throughput is calls per second across all clients.

| Workload | v1 `ofi+tcp` | v2 `ofi+tcp` | | v1 `sm2` | v2 `na+sm` | |
| --- | --- | --- | --- | --- | --- | --- |
| W1, 64 B, 1 client, p50 | 4.303 ms | 0.081 ms | 53x | 4.271 ms | 0.067 ms | 64x |
| W1, 64 B, 8 clients | 426 calls/s | 7,811 calls/s | 18x | 419 calls/s | 42,994 calls/s | 103x |
| W2, 4 KiB, 1 client, p50 | 10.076 ms | 0.190 ms | 53x | 10.277 ms | 0.091 ms | 113x |
| W2, 4 KiB, 8 clients | 184 calls/s | 4,863 calls/s | 26x | 175 calls/s | 27,665 calls/s | 158x |

**Bulk.** W3 echoes one payload per call from one client. The figures are
payload MiB per second of round trip.

| Payload | v1 `ofi+tcp` | v2 `ofi+tcp` | | v1 `sm2` | v2 `na+sm` | |
| --- | --- | --- | --- | --- | --- | --- |
| 1 MiB | 49 | 2,669 | 54x | 0.6 | 3,875 | 6,000x |
| 16 MiB | 68 | 1,749 | 26x | 0.6 | 3,119 | 4,800x |
| 256 MiB | 52 | 1,900 | 37x | not run | 3,390 | |

**Python.** W1 with 64 B payloads and one client, except the last row, which
is eight clients against a Python service.

| Pairing | v2 `ofi+tcp` | against v1 `ofi+tcp` | v2 `na+sm` | against v1 `sm2` |
| --- | --- | --- | --- | --- |
| C client, C service | 0.081 ms | 53x | 0.067 ms | 64x |
| Python client, C service | 0.091 ms | 47x | 0.071 ms | 60x |
| C client, Python service | 0.130 ms | 33x | 0.102 ms | 42x |
| Python client and service | 0.140 ms | 31x | 0.091 ms | 47x |
| 8 clients, Python service | 6,357 calls/s | 15x | 18,311 calls/s | 44x |

No call failed in any run. The Python service held all eight clients without
a stall, which is the second half of the exit criterion.

**Success criteria that can be judged now.**

| Criterion | Target | Result |
| --- | --- | --- |
| Small RPC round trip, C client, `ofi+tcp` | At most one tenth of v1 | One 53rd. Met. |
| Small RPC round trip, Python client through the binding | At most one half of v1 | One 47th on `ofi+tcp`. Met. |
| Small RPC round trip, Python service, C client | At most one half of v1 | One 33rd on `ofi+tcp`. Met. |
| Throughput at eight concurrent clients | At least four times v1 | 18 times on `ofi+tcp` and 103 times on shared memory, and 15 and 44 times with the Python service. Met. |
| Bulk bandwidth, 16 MiB and above | At least eighty percent of Mercury's own bulk benchmark | Not measured yet. `hg_bw_read` and `hg_bw_write` are in the image. |

The other criteria belong to later phases: W5, W7, unsafe deserialization,
lines of code and the SPANK flow.

**What the matched pairing shows.**

- v1's small-RPC cost does not depend on the transport. W1 takes 4.29 ms
  over tcp, 4.30 ms over `ofi+tcp` and 4.27 ms over `sm2`, because Python
  dominates it. Pairing providers barely moves the small-RPC ratios.
- Bulk is where the pairing matters. Over `ofi+tcp`, v1 moves a W3 payload
  by RMA. 1 MiB takes 20 ms rather than the 1.46 s it takes over tcp, and
  256 MiB completes in 4.9 s where tcp would take about six minutes a call.
  Ratios in the thousands against v1 over tcp measure v1's inline base64
  path, not its best one. Against v1 on the same provider, v2's bulk rate is
  26 to 54 times higher.
- v1's `sm2` has no RMA. Its W3 payloads travel inline, and above the
  256 KiB eager buffer they go over TCP, so the shared-memory W3 pair sets
  v2's shared memory against v1's inline path. 256 MiB was not run on
  `sm2`, at about six minutes a call.
- v1 over `sm2` spends more CPU for the same latency. At W1 it uses 5.5 ms a
  call in the client and 5.4 ms in the service, against 2.1 and 2.4 ms over
  `ofi+tcp`.
- Peak memory is the least settled figure. In W1 the C service peaked at
  16 MiB on `na+sm` and 34 MiB on `ofi+tcp` against a C client, but at
  94 and 116 MiB against the Python client, where v1's service peaked at
  44 and 56 MiB. The same service code should not care which language
  calls it, so this wants a closer look before memory is quoted. From
  16 MiB payloads up v2 is well below v1, at 361 MiB against 1,781 MiB for
  256 MiB. The Python service peaks between 104 and 172 MiB.
- Eight clients over `ofi+tcp` are CPU-bound. They share four CPUs with the
  service and its progress threads, and v2 manages 7,811 calls/s with eight
  clients against 12,047 with one, so that row understates v2. `na+sm`
  leaves out the network stack and scales from 13,912 to 42,994 calls/s.

## Phase 1 Results

Phase 1's exit criterion is met. The directory merged into `defw2-prototype`
on 30 September 2026 as `openQSE/DEFw` #27, and `openQSE/DEFw` #28 then let
one process serve the directory and call it too. Everything in the phase's
scope is built: `defw2-dirsvc`, registration, heartbeats, generations,
resolve, the binding cache and the address-file bootstrap.

**The lifecycle.** A killed service has to be `TIMED_OUT` within the timeout,
and its restart has to get a new generation. The directory's tests show both,
in the store with a 50 ms timeout, and in the served directory, whose own
timer times a quiet record out. Across real processes it ran on 6 October
2026: `defw2-dirsvc` with its default 15 s timeout, and a `defw2-echo` that
registered itself and was then killed with `SIGKILL`, so it never
deregistered. `defw2-dirsvc dump` showed the record at each step:

```
echo-node-1   qfw.echo   UP             1  na+sm://678-0
echo-node-1   qfw.echo   TIMED_OUT      1  na+sm://678-0
echo-node-1   qfw.echo   UP             2  na+sm://925-0
echo-node-1   qfw.echo   DEREGISTERED   2  -
```

In two runs the record was `TIMED_OUT` 15.0 and 14.6 s after the kill. The
timeout counts from the last heartbeat, and the directory scans every 250 ms.
The restarted service came back as generation 2, and stopped cleanly it
deregistered.

**W4.** 1,000 resolves against three registered services, all three runs in
one session on 30 September 2026. No resolve failed.

| Run | p50 | p99 | Resolves a second | CPU a call | Peak RSS |
| --- | --- | --- | --- | --- | --- |
| `na+sm`, one node | 77.7 µs | 159.5 µs | 11,843 | 40.4 µs | 8.4 MiB |
| `ofi+tcp`, one node | 92.4 µs | 157.1 µs | 10,492 | 53.2 µs | 27.6 MiB |
| `ofi+tcp`, `c1` to `slurmctld` | 108.7 µs | 204.0 µs | 8,862 | 63.8 µs | 27.6 MiB |

The comparison campaign measured W4 against v1 as well. One client resolves
in 0.109 ms on `ofi+tcp` against v1's 6.369 ms, and eight make 20,889
resolves a second against v1's 316. See the
[comparison report](comparison_report_v2.md).

## Phase 2 Results

Phase 2's exit criterion is met. W5 and W6 run from C and Python, and W7 runs
unchanged at the application level. W5 and W6 were measured on 3 October
2026, and W7 on 2 October.

**How it was measured.** The QFw-SLURM-Cluster image, built from its
`defw2-prototype` branch. QFw's fake IQM QPM ran on `fake-iqm-head`, in a
plane of its own started afresh for every run, and the clients ran on `c1`.
The two nodes share the same four CPUs, so the clients and the QPM compete
for them, and the Docker VM has 8 GB. One QFw installation served both versions:
QFw `defw2-prototype` with openQSE/QFw#89, and DEFw `defw2-prototype` with the
harness at `42a53f8`, built with v2. `QFW_DEFW_VERSION` was the only
difference between them. v1 ran on `ofi+tcp`, as v2 does, with one W5 run on
tcp for reference. Both logged as Phase 0 did, at `error`, with Python's
logging at `critical`. QFw's own default for a QPM is `debug,DEFW_ALL`, which
on v1 writes about half a megabyte a job. Profiling was on.

A job is `async_run`, then `read_cq` back to back until the completion is
ready. The fake sleeps about a millisecond a job and reports how long, and
overhead is the job less that time, the design's `qfw.app.job` minus backend.
The fake had eight slots, the concurrent jobs its device profile declares,
rather than the one a single host gives it.

Three clients ran each workload. QFw's own client code, its `QPMResolver` and
v1 calls, ran on v1, and unchanged on v2 through `defw2.compat`. The typed C
and Python clients ran on v2. The harness is in `src2/bench`, and its README
says how to run it.

**W5.** A fixed 4-qubit circuit, 1,000 jobs a client, except v1 at eight
clients, which ran ten, see below. Jobs per second at eight clients is the
median client's rate times eight, for the reason in the QFw findings below.

| Client | DEFw | Clients | Overhead p50 | Overhead p99 | Job p50 | Polls a job | Jobs/s |
| --- | --- | --- | --- | --- | --- | --- | --- |
| QFw | v1 | 1 | 12.130 ms | 13.842 ms | 13.257 ms | 1.0 | 75 |
| QFw | v2 | 1 | 0.791 ms | 3.142 ms | 1.909 ms | 4.7 | 496 |
| Python | v2 | 1 | 0.732 ms | 2.663 ms | 1.853 ms | 5.2 | 510 |
| C | v2 | 1 | 0.821 ms | 2.827 ms | 1.946 ms | 5.0 | 478 |
| QFw | v1 | 8 | 91.621 ms | 271.565 ms | 94.485 ms | 2.8 | 74 |
| QFw | v2 | 8 | 18.125 ms | 26.753 ms | 19.395 ms | 6.4 | 409 |
| Python | v2 | 8 | 18.030 ms | 26.993 ms | 19.277 ms | 6.4 | 411 |
| C | v2 | 8 | 15.992 ms | 25.084 ms | 17.225 ms | 6.1 | 452 |

v1 on tcp gave 12.126 ms of overhead with one client, the same as on
`ofi+tcp`.

**W6.** A 20-qubit statevector, 16 MiB, 20 jobs from one client. Collect is
the `read_cq` that delivered it. For QFw's client it includes decoding it,
since an application has not got its result until then.

| Client | DEFw | Job p50 | Collect p50 | Statevector on collect |
| --- | --- | --- | --- | --- |
| QFw | v1 | 19.634 s | 19.296 s | 0.8 MiB/s |
| QFw | v2 | 19.649 ms | 9.514 ms | 1,509 MiB/s |
| Python | v2 | 19.407 ms | 9.261 ms | 1,515 MiB/s |
| C | v2 | 19.740 ms | 9.536 ms | 1,470 MiB/s |

**W7.** From openQSE/QFw-SLURM-Cluster#31: `qfw_qiskit_simple.sh` with 4
qubits, its QPM a site service, under Slurm, timed as a whole.

| QPM | v1 | v2 |
| --- | --- | --- |
| NWQ-Sim | 22.8 s | 4.4 s |
| Fake IQM | 22.7 s | 4.7 s |

Both versions returned the same statevector from NWQ-Sim, and the same counts
and reservation from the fake. `qfw_mpi_smoke.sh` ran on v1 from the same
installation, beside the v2 plane, in 15.2 s.

**Bulk.** Mercury's own bulk benchmark against v2's W3, `c1` to
`fake-iqm-head` over `ofi+tcp`, the pair W5 and W6 ran on. Mercury's moves
one way, 64 transfers a call. W3 moves its payload both ways each call, a
pull and a push with the RPC inside the time, so its rate here counts both.
Mercury's could not run above 32 MiB on the 6 GiB node, since it keeps 64
buffers in flight.

| Rate | 16 MiB | 32 MiB |
| --- | --- | --- |
| Mercury `hg_bw_read`, server push | 3,430 MiB/s | 3,407 MiB/s |
| Mercury `hg_bw_write`, server pull | 3,419 MiB/s | 3,411 MiB/s |
| v2 W3, both ways | 3,276 MiB/s | 4,054 MiB/s |
| v2 against Mercury | 96% | 119% |

W6's collect pushes 16 MiB one way through the Python QPM at about 1,500
MiB/s, 44% of Mercury's push. The rest of its 9.5 ms is the RPC and the
QPM's own work.

**Success criteria that can be judged now.**

| Criterion | Target | Result |
| --- | --- | --- |
| Framework overhead per job in W5 | At most one half of v1 | One 15th for QFw's own code on v2, 0.79 ms against 12.13 ms, and about the same for the typed clients. Met. |
| Bulk bandwidth, 16 MiB and above | At least eighty percent of Mercury's own bulk benchmark | 96% at 16 MiB and 119% at 32 MiB, for W3 against Mercury on the same pair. Met. |
| Application-level regressions in W7 | None | None. Met. |

The rest belong to later phases: unsafe deserialization over the whole of
v2, lines of code and the SPANK flow.

**What the measurements show.**

- At one client v2 costs about 0.8 ms a job beyond the QPM's own run,
  whichever client calls it. QFw's own code through `defw2.compat` costs no
  more than the typed Python client. v1 costs 12.1 ms, and as in Phase 0 its
  transport makes no difference.
- v2 polls about five times a job and v1 once. A v1 `read_cq` takes 6.9 ms,
  longer than the job, so v1's first poll finds it done.
- At eight clients QFw's QPM is the limit, not DEFw. v2 holds 410 to 450 jobs
  a second, fewer than the 480 to 510 one client gets alone, because the QPM
  runs in one Python interpreter and every poll costs it CPU. The clients
  share its four CPUs, so what a client spends is taken from the QPM. A C
  client spends 0.40 ms of CPU a job, a Python one 0.55 ms and QFw's 0.64 ms,
  and at eight clients the C clients got the most through. Events, in Phase
  3, take the polling away.
- v1 at eight clients ran 74 jobs a second over ten jobs a client, at 92 ms
  of overhead a job, and 3 of its 80 jobs failed in QFw's QPM. With a
  hundred jobs a client it did not finish in 30 minutes. Its QPM sat at 100%
  of one CPU, and its scheduler reported `failed to mark task failed:
  rc=-7`.
- W6 is where the bulk path shows. v2 delivers 16 MiB in about 9.5 ms,
  1,500 MiB/s, through a Python service and QFw's controller. v1 carries the
  statevector as base64 text inside its YAML message. It takes 19.3 s to
  deliver it, and its client spends 5.3 s of CPU on it.

**What the measurements found in QFw.** Two problems in QFw's QPM are fixed
by openQSE/QFw#89. Both affect any QPM, and v2 exposed them.

- The controller sized every completion record for
  `max-bytes-per-reservation` with `repr`, which spells a byte as up to four
  characters. On v2 a statevector travels raw, and building that text took
  216 ms for 16 MiB, under the controller's lock. Every `read_cq` waited
  behind it, and W6's collect took 230 ms before the fix and 9.5 ms after.
  It also counted the statevector about three times against the budget.
- `submit_provider_async` looks a task up and then binds the provider's
  handle, taking the lock for each step. A fast provider's own thread can
  finish and retire the task in between, and the bind raised `KeyError`.

Two are not fixed.

- QFw's out-of-resources queue races. `process_oor_queue` runs in several
  threads at once, each provider completion and every `read_cq`, and two can
  take the same queued task. The second finds it retired, and the error
  surfaces in some other client's call, or kills the completion thread before
  it hands over its own task's result. In the table's runs at eight clients
  three jobs in 24,000 failed: two of 8,000 for C, none for Python and one
  for QFw's client. One of them lost its completion and waited out the 60 s
  call timeout, which is why jobs per second at eight clients is taken from
  the median client. The harness retries the unmeasured first job and gives
  every job the call timeout, so a lost completion costs a job and not a
  run. This is openQSE/QFw#91.
- Every result `read_cq` collects is kept. `UTIL_QPM.read_cq` appends each
  one to `all_results`, which nothing reads or empties, so a W6 job leaves
  its 16 MiB behind in the QPM for good. This is openQSE/QFw#92.

**Not run.** The shared-memory pair Phase 0 set beside `ofi+tcp`. QFw's plane
finds its directory from a host and a port, which `na+sm` does not have.

## Phase 3 Results

Phase 3's exit criterion is met. Events, the document tier and the
comparison campaign are built, and the campaign ran on 5 October 2026. The
[comparison report](comparison_report_v2.md) evaluates every success
criterion.

| Criterion | Verdict |
| --- | --- |
| Small RPC round trip, C client, `ofi+tcp` | Met, one 44th of v1 |
| Small RPC round trip, Python client through the binding | Met, one 40th |
| Small RPC round trip, Python service, C client | Met, one 32nd |
| Throughput at eight concurrent clients | Met, 58 times v1 on `ofi+tcp` |
| Bulk bandwidth, 16 MiB and above | Not met at 256 MiB, 79.5% of Mercury on `ofi+tcp` and 69% on shared memory. Met at 16 MiB, 94% and 88%. The shortfall is the echo service allocating its buffer on every call, and with one buffer kept between calls 256 MiB reaches 97% and 87%. Met with the buffer pool, re-measured on 6 October with Mercury in the same session: 92% and 90% at 16 MiB, 97% and 86% at 256 MiB |
| Framework overhead per job in W5 | Met, one 15th to one 17th |
| Unsafe deserialization on any path | Met, none found |
| Application-level regressions in W7 | Met, none |
| DEFw-owned lines of code for equivalent function | Not met, 9,349 against 9,337 |
| C caller experience | Met, 93 lines |

Phase 0 left peak memory unsettled. Its spread was the kernel's transparent
huge pages, which the harness now turns off for every process it measures.

## Appendix A: DEFw v1 Inventory

Measured on the current `master`, generated SWIG wrappers excluded.

| Area | Files | Approximate lines | Role |
| --- | --- | --- | --- |
| C runtime | `defw_sl.c`, `defw_listener.c`, `libdefw_agent.c`, `libdefw_connect.c`, `libdefw_global.c`, `defw_python.c` | 4,200 | Startup, listener, agents, TCP, embedded Python |
| C transport | `defw_transport.h`, `defw_transport_tcp.c`, `defw_transport_ofi.c` | 1,500 | Transport vtable, OFI endpoint, RMA |
| C headers and lists | `defw_agent.h`, `defw_common.h`, `defw_message.h`, `defw_list.h`, others | 1,300 | Types, wire structures, intrusive lists |
| Python infrastructure | `python/infra/*.py` | 6,600 | Proxy model, workers, directory, peers, attachments, config, telnet, experiments |
| Python services and APIs | `svc_dirsvc`, `svc_launcher`, test services, `api_*` | 1,500 | Directory, launcher, echo and counter tests |
| Tests | `tests/`, `python/tests/` | | Directory, peer events, transport, SWIG contracts, runner |

QFw's remote API surface that v2 must eventually carry: 44 methods across
six QPM categories and 13 directory methods. 87 Python files in QFw and DEFw
import DEFw infrastructure.

## Appendix B: Dependencies and Licenses

| Component | Pinned version | License | Notes |
| --- | --- | --- | --- |
| Mercury | 2.4.1 | BSD-3-Clause | Copyright Argonne, The HDF Group, Intel, HPE. Bundles Boost preprocessor headers under the Boost Software License. The oldest release that Spack allows with libfabric 2.x. |
| Margo | 0.24.4 | Argonne open source license | BSD-3-style with a DOE contract notice. Releases before 0.24.3 crash with the default monitor under load, issue #322. Releases before 0.24.4 race to register an RPC on its first forward to a provider, issue #325, which `libdefw2` avoids by registering first. |
| Argobots | 1.2 | Argonne modified BSD | Requires an acknowledgment line in distributed documentation. The 1.2 release reports its version as 1.2rc1. |
| json-c | 0.18, from the distribution | MIT | Margo dependency. Margo accepts any version, and Slurm in the container already links the distribution package. |
| libfabric | 2.3.1 in the container, 2.6.0 upstream | BSD-2 or GPLv2 at the user's choice | Already a DEFw dependency. BSD is chosen. |
| cffi | current | MIT | Python binding. |
| DEFw, QFw | | BSD-3-Clause | UT-Battelle and openQSE. |

Distribution obligations: reproduce the copyright notices and disclaimers in
binary distributions, carry the Argobots acknowledgment, and do not use the
Argonne or DOE names to endorse QFw. Contributions upstream to Mercury
require its Contributor License Agreement.

## Appendix C: References

- Mercury: https://mercury-hpc.github.io/ and https://github.com/mercury-hpc/mercury
- Margo API and tutorials: https://mochi.readthedocs.io/en/latest/margo/api.html
- Margo JSON configuration: https://mochi.readthedocs.io/en/latest/margo/09_config.html
- Margo profiling and diagnostics: https://github.com/mochi-hpc/mochi-margo/blob/main/doc/debugging.md
- PyMargo and the GIL caveat: https://mochi.readthedocs.io/en/latest/pymargo.html
- Mochi interoperability: https://mochi.readthedocs.io/en/latest/interop.html
- DAOS source README, CaRT over Mercury and libfabric: https://github.com/daos-stack/daos/blob/master/src/README.md
- Enhancing RPC on Slingshot for Aurora's DAOS Storage System: https://dl.acm.org/doi/10.1145/3757348.3757350
- Amir Shehata's C-centric service interface and RPC requirements, the document this proposal responds to: `docs/requirements-c.md` on the `release/v0.1` branch of `openQSE/QFw`
- QFw detailed design, source of the directory record model, service generations and API categories reused here: `docs/detailed-design.md` on the `release/v0.1` branch of `openQSE/QFw`
- QFw Slurm plugin detailed design, which describes the gateway daemon and QSGP as a temporary C-to-Python boundary: `docs/detailed-design-slurm-plugin.md` on the `release/v0.1` branch of `openQSE/QFw`
- QFw benchmarking design, source of the span and metric vocabulary and the report schema this proposal emits: `docs/benchmarking-design.md` in `openQSE/QFw`
- DEFw v1 libfabric transport design, the phased OFI and RMA work this proposal supersedes: `docs/libfabric-transport-design.md` in `openQSE/QFw`
- `openQSE/DEFw` issue #9, Support C services, open since April 2026: https://github.com/openQSE/DEFw/issues/9
- `openQSE/DEFw` pull requests #15 and #16, the merged libfabric transport phases, and #17, trace-context propagation: https://github.com/openQSE/DEFw/pulls
- `openQSE/QFw` issue #49, QFw performance optimization, which the framework-overhead measurement feeds: https://github.com/openQSE/QFw/issues/49
