# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile and exercise the frontend's real nbGLConvert under a spawn-denying sandbox.

The applied frontend series supplies the production block. The unmodified 18-check
test-glcoreir-host.py supplies every request; each worker reply is compared byte for
byte with the sandboxed NAM reply. A real sandbox-exec profile denies process-fork
and process-exec. On the pre-0149 series the first request fails with the known EPERM
refusal; with 0149 it takes the in-process lane. The first request also checks the
unsandboxed worker lane and two requests in one sandboxed process (one spawn attempt,
one transition line). Xcode and macOS's GL compiler 32023 are required; no tablet.
"""
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[5]
NAM = ROOT / "tooling/metal/nam-ssbo-range"
HERE = NAM / "host/glcoreir"
FRONTEND = NAM / "source/build/c179-frontend-inputs/piano/tooling/metal/turnip-a830/frontend"
BASE = NAM / "source/build/c179-frontend-inputs/AdrenoMetal/NativeBridgeMetalFrontend.mm"
PROFILE = '(version 1)(allow default)(deny process-fork)(deny process-exec*)'
INLINE = 'native-metal: GLCoreIR in-process (compiler launch refused:'

PREFIX = r'''#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach/mach_vm.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <vector>
static long spawnAttempts;
static int countSpawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                      const posix_spawnattr_t *attr, char *const argv[], char *const envp[]) {
    ++spawnAttempts;
    return ::posix_spawn(pid, path, actions, attr, argv, envp);
}
#define NBLOG(...) do { NSString *line=[NSString stringWithFormat:__VA_ARGS__]; \
    fprintf(stderr,"%s\n",line.UTF8String?:"?"); } while(0)
#define posix_spawn countSpawn
'''

SUFFIX = r'''
#undef posix_spawn
struct SpawnReport {
    ~SpawnReport() {
        const char *name=getenv("NAM_GL_COREIR_TEST_SPAWNS");
        if(name) { FILE *out=fopen(name,"w"); if(out) { fprintf(out,"%ld\n",spawnAttempts); fclose(out); } }
    }
};
static bool request(NBGLRequest &req) {
    ssize_t first;
    do { first=read(STDIN_FILENO,&req,sizeof req); } while(first<0 && errno==EINTR);
    if(!first)return false;
    if(first!=sizeof req)return false;
    return true;
}
int main() {
    @autoreleasepool {
        SpawnReport report;
        NBGLRequest req{};
        while(request(req)) {
            if(req.irSize<8 || req.irSize>nbGLLimit || req.inputsSize>2+2*UINT16_MAX ||
               req.variantSize>nbGLLimit || req.stage<1 || req.stage>3) {
                nbGLRefuse(@"bad request"); return 1;
            }
            std::vector<uint8_t> ir(req.irSize),variant(req.variantSize);
            NSMutableData *inputs=[NSMutableData dataWithLength:req.inputsSize];
            if(!nbGLTransfer(0,ir.data(),ir.size(),false) ||
               !nbGLTransfer(0,variant.data(),variant.size(),false) ||
               !nbGLTransfer(0,inputs.mutableBytes,inputs.length,false)) {
                nbGLRefuse(@"short request"); return 1;
            }
            NSData *record=[NSData dataWithBytes:ir.data() length:ir.size()];
            NSData *plugin=[NSData dataWithBytes:variant.data() length:variant.size()];
            dispatch_data_t description=inputs.length ? dispatch_data_create(inputs.bytes,inputs.length,nil,
                DISPATCH_DATA_DESTRUCTOR_DEFAULT) : nil;
            NSData *info=nil;
            NSData *air=nbGLConvert(record,description,plugin,req.stage,&info);
            if(!air)return 1;
            NBGLReply reply={(uint32_t)air.length,(uint32_t)info.length};
            if(!nbGLTransfer(1,&reply,sizeof reply,true) ||
               !nbGLTransfer(1,(void *)air.bytes,air.length,true) ||
               !nbGLTransfer(1,(void *)info.bytes,info.length,true))return 1;
        }
        return 0;
    }
}
'''


def run(command, **kwargs):
    return subprocess.run(command, capture_output=True, timeout=kwargs.pop('timeout', 300), **kwargs)


def checked(command, **kwargs):
    result = run(command, **kwargs)
    if result.returncode:
        raise AssertionError(f"command failed: {command!r}\n{result.stdout.decode()}\n{result.stderr.decode()}")
    return result


def patched_frontend(work):
    target = work / 'frontend.mm'
    env = {key: value for key, value in os.environ.items() if key != 'NMB_FRAME_ROWS'}
    checked(['python3', '-B', str(FRONTEND / 'piano-frontend-patch.py'), str(BASE), str(target)], env=env)
    for patch in sorted(FRONTEND.glob('*.patch')):
        with patch.open('rb') as source:
            checked(['/usr/bin/patch', '-f', '-s', '-F', '0', '-V', 'never', '-r', '/dev/null', str(target)],
                    stdin=source, env={**env, 'LC_ALL': 'C'})
    return target.read_text()


def conversion_block(source):
    start = '#include "GLCoreIRProtocol.h"'
    end = '__attribute__((visibility("hidden")))\n@interface NBGLFunction'
    assert start in source and end in source, 'nbGLConvert block markers changed'
    return source[source.index(start):source.index(end)]


def spawn_count(path):
    try:
        return int(path.read_text().strip())
    except FileNotFoundError:
        return -1


class PreChange(Exception):
    pass


def protocol(env, count_path):
    env = env.copy()
    env['NAM_GL_COREIR_TEST_SPAWNS'] = str(count_path)
    count_path.unlink(missing_ok=True)
    return env


def main():
    with tempfile.TemporaryDirectory(prefix='nam-glcoreir-inproc-') as temporary:
        work = Path(temporary).resolve()
        source = patched_frontend(work)
        generated = work / 'nbgl_host.mm'
        generated.write_text(PREFIX + conversion_block(source) + SUFFIX)
        worker = work / 'nam-gl-compiler'
        driver = work / 'nbgl-host'
        common = ['xcrun', 'clang++', '-target', 'arm64-apple-macos14.0', '-std=c++17', '-fobjc-arc', '-O2',
                  '-Wall', '-Wextra', '-Werror', f'-I{FRONTEND}', '-framework', 'Foundation']
        checked(common + [str(HERE / 'nam-gl-compiler.mm'), '-o', str(worker)])
        inprocess = HERE / 'GLCoreIRInProcess.mm'
        sources = [str(generated)] + ([str(inprocess)] if inprocess.exists() else [])
        checked(common + ['-Wno-unused-function', '-Wexit-time-destructors', '-Werror=exit-time-destructors',
                          '-x', 'objective-c++'] + sources + ['-o', str(driver)])
        # sandbox-exec applies the profile before its initial exec. Permit that one exact path only;
        # the adjacent nam-gl-compiler remains covered by both denial rules.
        initial_exec = f'(allow process-exec (literal "{driver}"))'
        boxed = ['sandbox-exec', '-p', PROFILE + initial_exec, str(driver)]
        real_run = subprocess.run
        requests = 0
        first = True
        serial = 0
        first_request = None
        built = []

        def paired_run(command, **kwargs):
            nonlocal requests, first, serial, first_request
            if Path(command[0]).resolve() != worker:
                return real_run(command, **kwargs)
            reference = real_run(command, **kwargs)
            request = kwargs['input']
            requests += 1
            serial += 1
            count_path = work / f'spawns-{serial}'
            env = protocol(os.environ, count_path)

            if first:
                first_request = request
                primary = real_run([str(driver)], env=env, **kwargs)
                assert primary.returncode == reference.returncode == 0, primary.stderr.decode()
                assert primary.stdout == reference.stdout, 'unsandboxed AIR differs from the worker'
                assert spawn_count(count_path) == 1, 'unsandboxed request did not spawn exactly one worker'
                assert INLINE not in primary.stderr.decode(), 'unsandboxed request took the in-process lane'
                print('PASS unsandboxed nbGLConvert spawns the worker and returns byte-identical AIR')

            got = real_run(boxed, env=env, **kwargs)
            error = got.stderr.decode()
            if 'GLCoreIR refused: compiler launch: Operation not permitted' in error:
                print('KNOWN-POSITIVE sandbox-exec denied posix_spawn: ' + error.strip())
                raise PreChange('the sandboxed NAM block still refuses instead of compiling in-process')
            assert got.returncode == reference.returncode, error
            assert got.stdout == reference.stdout, f'request {requests}: NAM reply is not byte-identical to the worker'
            assert 'GLCoreIR refused: compiler launch' not in error, error
            if reference.returncode:
                reason = reference.stderr.decode().strip().removeprefix('NAM GL compiler: ')
                assert reason and reason in error, f'request {requests}: refusal reason differs: {reason!r} / {error!r}'
            else:
                difference = [line for line in reference.stderr.decode().splitlines()
                              if 'input description differs from the AIR' in line]
                for line in difference:
                    assert line in error, f'request {requests}: missing input-description line: {line}'
            if not reference.returncode:
                built.append((request, reference.stdout))
            malformed = int.from_bytes(request[12:16], 'little') > 2 + 2 * 65535
            if not malformed:
                assert spawn_count(count_path) == 1, f'request {requests}: sandbox spawn attempts != 1'
                assert error.count(INLINE) == 1, f'request {requests}: transition line count != 1: {error}'

            if first:
                count_path = work / 'spawns-pair'
                env = protocol(os.environ, count_path)
                pair = real_run(boxed, input=request + request, capture_output=True, timeout=kwargs.get('timeout', 25), env=env)
                assert pair.returncode == 0 and pair.stdout == reference.stdout * 2, pair.stderr.decode()
                assert spawn_count(count_path) == 1, 'two requests in one process attempted a second spawn'
                assert pair.stderr.decode().count(INLINE) == 1, 'two requests logged more than one transition line'
                print('PASS two sandboxed requests in one process: one spawn attempt, one transition line')
                first = False
            return reference

        subprocess.run = paired_run
        argv = sys.argv
        sys.argv = [str(HERE / 'test-glcoreir-host.py'), str(worker)]
        try:
            runpy.run_path(str(HERE / 'test-glcoreir-host.py'), run_name='__main__')
        except SystemExit as exit:
            assert exit.code == 0, f'the original 18-check worker test exited {exit.code}'
        finally:
            subprocess.run = real_run
            sys.argv = argv
        assert requests == 17, f'expected the original test\'s 17 protocol requests, got {requests}'
        # The in-process lane lives as long as the client (Firefox's GPU process): repeated compiles must not grow it.
        # The GLDBuiltins buffer (574 KB) leaked once per linking compile before it was disposed.
        def peak_rss(rounds):
            stream = b''.join(request for request, _ in built) * rounds
            env = protocol(os.environ, work / f'spawns-rss-{rounds}')
            got = real_run(['/usr/bin/time', '-l'] + boxed, input=stream, capture_output=True, timeout=300, env=env)
            assert got.returncode == 0, got.stderr.decode()[-2000:]
            assert got.stdout == b''.join(reply for _, reply in built) * rounds, 'repeated in-process replies differ'
            line = [l for l in got.stderr.decode().splitlines() if 'maximum resident set size' in l]
            return int(line[0].split()[0])
        small, large = peak_rss(2), peak_rss(42)
        growth = (large - small) / 1048576
        assert growth < 6, f'peak RSS grew {growth:.1f} MB over 40 extra rounds of {len(built)} compiles'
        print(f'PASS {40 * len(built)} extra in-process compiles in one sandboxed process: peak RSS +{growth:.1f} MB (< 6)')
        count_path = work / 'spawns-missing-worker'
        env = protocol(os.environ, count_path)
        worker.rename(work / 'nam-gl-compiler-hidden')
        missing = real_run([str(driver)], input=first_request, capture_output=True, timeout=25, env=env)
        missing_error = missing.stderr.decode()
        assert missing.returncode == 1 and 'GLCoreIR refused: compiler launch: No such file or directory' in missing_error
        assert INLINE not in missing_error and not missing.stdout
        print('PASS ENOENT keeps the original compiler-launch refusal (no in-process fallback)')
        print('PASS all 18 existing checks: every sandboxed in-process AIR/reply is byte-identical to the worker')
        print('RESULT PASS')


if __name__ == '__main__':
    try:
        main()
    except PreChange as error:
        print(f'FAIL: {error}')
        print('RESULT FAIL (pre-0149 known-positive)')
        sys.exit(1)
    except (AssertionError, subprocess.TimeoutExpired) as error:
        print(f'FAIL: {error}')
        print('RESULT FAIL')
        sys.exit(1)
