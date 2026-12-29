// SPDX-License-Identifier: BSD-2-Clause-Patent
// Find what a neural-engine program was compiled from, from the daemon's folder naming, and keep an entry for it in the
// helper's own store on the device (model content never leaves the device and is never packaged):
//  - the compiler's input graph, copied, when the compiler left one;
//  - else, for a Core ML "ML Program", a small table that names the model's model.mil and the tensors the compiled
//    program binds (anemil.h). The model and its weights stay where they are and are read at each load.
#ifndef PIANO_ANESTORE_H
#define PIANO_ANESTORE_H
#include <stddef.h>
#include <stdint.h>

enum { kASMaxRoots = 4 };
typedef struct {
    // The neural-engine daemons' cache folders (system daemon, per-user daemon). Under each root R the programs are
    // in R/<system build>/ModelAssetsCache and the compiler's input in R/tmp.
    const char *daemon_root[kASMaxRoots];
    int n_roots;
    const char *store_root;   // the helper's store, e.g. /private/var/piano/ane-store
    uint64_t limit;           // bytes it may hold (as_clean); 0: made from the size of its volume
    const char *cache_version; // the disk cache's version (anecache.h); NULL: the helper build's
    uint64_t cache_limit;     // bytes of cached graphs and plans; 0: kACacheDefaultLimit
} ASConfig;

// What the kernel said while the files of one create were opened (as_open_model): how many opens, how many of them under
// the client's identity (root only), the thread's uid and gid as geteuid()/getegid() read them after the switch, and
// whether they were not the ones asked for (no file is opened then: the create is refused).
typedef struct { unsigned opens, switched, uid, gid, wrong; } ASOpened;
typedef struct { unsigned uid, gid; ASOpened *opened; } ASRights;      // opened: NULL, or the create's record (copies share it)

// Who asked the daemon for the program, as the create arguments say it (an ML Program's own record names only a cache
// folder: its model file is the one this process holds open while it loads).
typedef struct {
    int pid;                  // 0: not known
    const char *identity;     // "<model name>_<function>__Op<N>_..."
    ASRights rights;          // the process's own (as_rights_of), from when it asked
    const char *program_file; // the compiled file the daemon loads, as the create arguments name it (NULL or "": none)
} ASClient;

// cache_id is "<H1>_<H2>" (two 64-digit upper-case hex numbers). On success graph_dir names a store entry that
// ag_load_with reads and source (if not NULL) receives the model path.
// A program compiled ahead of time (a system framework's X.H16.espresso.hwx) has no record and no compiler input; its
// folder H1 is named after the compiled file's own path. When there is no record and client->program_file hashes to H1,
// that file is the program: 1 is returned, source receives the file's path, and nothing is in the store (aneport.h,
// ap_read_compiled, reads it).
// Returns 0, 1, or -1 with the reason in why: the caller refuses the program and records the reason.
int as_resolve(const ASConfig *cfg, const char *cache_id, const ASClient *client, char *graph_dir, size_t graph_len, char *source, size_t source_len,
               char *why, size_t why_len);

// A network's program in the daemon's cache can be of no use: the compiler's input is gone (the daemon empties R/tmp) and
// the store has no copy, because no helper was there when it was compiled. The daemon would load it forever and every load
// would be refused. Such programs are removed from the daemon's cache, so that the next load compiles them again: only those
// whose model is still there, and never an ML Program's (its model.mil is read instead). cache_id: that one program (as_resolve
// does it for a program it has to refuse, once), or NULL: all of them (before the engine is offered). Returns how many.
int as_drop_stale(const ASConfig *cfg, const char *cache_id);

// The network file of a model as the daemon's record names it: the path itself when it names a file, else the one in the
// model's folder. 0, or -1 when the path is too long or names an ML Program.
int as_net_path(const char *source, char *out, size_t len);

// The helper's rule for a weight file a graph names (used as the graph loader's opener; ctx is unused):
//  1. the compiler's own weight file in the store entry (net.additional.weights);
//  2. else an absolute path, opened with the rights of an unprivileged user ("nobody") when the helper is root, so
//     that a graph can never make the helper read a file its requester could not have read. A file on the sealed
//     system volume is used in place; any other is first cloned (copy-on-write) or copied into the store entry, because a
//     file that can still be truncated, or whose volume can go away, must not stay mapped in the helper. The copy's
//     name is made from the path: a client's file never has a name of its choice beside the helper's own.
int as_open_weights(void *ctx, const char *graph_dir, const char *named);

// The rule for a file of a model folder (rel, relative to bundle): opened with the rights of the process that loads the
// model when the helper is root, and never through a link inside the folder. ctx is an ASRights.
ASRights as_rights_of(int pid);       // an unprivileged user when the process is not there
int as_open_model(void *ctx, const char *bundle, const char *rel);

// An open file of a client's, for the store. as_sealed: it is on the sealed system volume and everyone may read it, so it
// can be used in place. as_copy: a new file `to` with its content, ours alone (mode 0600). 0, or -1 with errno.
int as_sealed(int fd);
int as_copy(int from, const char *to);

// The store's size. It has an entry for every program (<store>/<cache_id>) and a folder for every network the CPU child
// computes (<store>/run/<hash>, anecpu.h), and any client can add to both for as long as the helper runs. as_clean removes
// what was not used for the longest time until the rest is within the limit; what is held stays.
// The limit: a 64th of the volume, and no more than an eighth of what would be free without the store.
// These may be called from any thread. name: relative to the store.
void as_hold(const char *name);                  // before the first look at it
void as_release(const char *name);
void as_used(const char *path);                  // its last use is now
void as_wrote(void);                             // something was added
int as_grown(void);                              // is there something as_clean has not seen?
void as_clean(const ASConfig *cfg);

// A path beside `path`, on its volume, that no other thread or process uses: for what is made there and then put in place,
// and for what is on its way out. as_clean removes such leftovers. 0, or -1: too long.
int as_beside(const char *path, const char *what, char *out, size_t len);
void as_remove(const char *path);                // a folder with all that is in it, following no link

// Scan bytes for the first "<64 hex>_<64 hex>" string (the identifier inside a create request). Returns 1 when found.
int as_find_cache_id(const unsigned char *bytes, size_t len, char out[130]);

// Upper-case hex sha256 of a string (the naming rule's hash).
void as_sha256_hex(const char *s, char out[65]);

#endif
