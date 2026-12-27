# Zero-size buffer requests (W-258)

`direct-failure first reason=creation_buffer_refused ... op=newBufferNoCopy ... size=0` appears once in every WindowServer process.
It is an empty `newBufferWithBytesNoCopy:length:options:deallocator:` request answered with nil, before anything reaches the kernel.
It is not a full table and not a lost allocation.

| Request | Direct driver | Kernel user client | Apple's Metal (M5 Pro, macOS 27.2.1) |
|---|---|---|---|
| no-copy, length 0, any address | nil, never imported, deallocator not run | not reached; a direct call gets BadArgument, why=request | nil, deallocator not run |
| no-copy, null address, length > 0 | nil, counted | not reached; BadArgument, why=request | a buffer object |
| no-copy, 1 byte and up | imported | whole pages only | a buffer |
| no-copy, past the end of the address space | nil, counted | not reached; BadArgument, why=limit | nil |
| any size, object table full | nil, counted, the detail names BoImport | NoResources, why=objects | |

The driver's accounting keys a refusal by reason, op and cause, and prints a key at 1, 10, 100 ... The empty request and a real bad
range share one key, so after the empty request the next eight bad ranges of that process print nothing.

- `zero_events.py LOG [--console CONSOLE] [--boot TIME ...]` gives each event a verdict, its process, count range, frames before and
  after, and the kernel's table counters. It splits a log window into processes itself: the pid is often the same after a restart.
- `test-zero-buffer-host.py` checks the parser, replays the driver's own method (cut from the tree) and the real kernel user client.
  `--only reference` asks this Mac's Metal. `--require-quiet` fails while an empty request is still recorded as a failure.
- `fixtures/` holds the lines of three smokes: Step 95 (three boots, automatic login), Step 95v (password login), Step 92d (with
  summary lines). They were cut to the failure lines and their neighbouring hold lines. `*.console` has the kernel counters of the
  last Step 95 boot, without the client names.

Host results say nothing about a tablet. Only the fixtures are tablet records.
