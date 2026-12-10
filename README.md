# xmip-core-contract-python

An example, and no part of Xmip: a content contract written in Python, behind
a C shim that a node opens as a shared library through the module boundary,
`include/xmip_module.h` in
[xmip-core-abi](https://github.com/xmip-io/xmip-core-abi) (architecture
decision record ADR-0012). It is Apache-2.0, so a module made from it stays
its author's (ADR-0023, amendment 2026-11-28).

**It embeds the CPython interpreter in the process that loads it.** The shim
initializes CPython inside the host, unless something there already has, and
forwards every call of the contract table to Python on a thread attached to
the main interpreter. ADR-0018, amendment 2026-10-05, keeps CPython out of
Xmip's own processes unless configuration invites it, so this shows a module
of one's own, never one of Xmip's. The owner mounted it as an example on
2026-11-28: *Mount them all*.

## What it shows

- `python/xmip_contract.py`: the contract itself, `validate` judging a whole
  Stream against the bound descriptor and `implies` answering what the
  descriptor determines.
- `shim/xmip_python_shim.c`: the entrypoint, the contract table and the
  lifecycle as the C example in `example/contract-c_cpp` has them, in C23,
  with `XMIP_PYTHON_PATH` put first on the module search path. `start`
  takes a view of the main interpreter (PEP 788) and detaches the thread
  that initialized it; every call attaches through that view and releases,
  so a host may validate on any thread, and a call while the interpreter is
  finalizing answers `XMIP_E_UNAVAILABLE`.
- `tests/test_contract.py`: standard-library checks, the interpreter the
  only thing they need.

## Where it stands

Mounted at `example/contract-python` (ADR-0016, amendment 2026-11-28). It
needs CPython 3.15 with its development headers and a C23 compiler, with
`module/foundation/abi/include` on the include path; nothing in the estate
builds, tests or loads it yet (open problem 236).
