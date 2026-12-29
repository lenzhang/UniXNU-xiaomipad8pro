#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the code of patches/k273/0004 (launch constraint data) on the host.

The struct, the getters, the caller flags, the two places that record them and the initializer of the MAC hook are taken from the
patch and compiled into a small model of a process table: a launch records its caller, the new image replaces the old one, then
the hook hands the data to a policy. The policy is a consumer in its own translation unit, once with the one-byte structure of
26C5035r and once with the three getters of 26C60 and later. The policy's verdict is Apple's and is not modelled: the test
checks what it is told.

  test-launch-constraint-data.py [--patch FILE] [--xnu DIR]
      --patch  another version of the patch (the regression check runs the previous one and must fail)
      --xnu    an xnu source of the 27.3 line before 0004: the patch must apply there (read only)
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / 'patches/k273/0004-amfi-launch-constraint-data.patch'
XNU = None
GETTERS = ('is_exec', 'caller_is_platform_binary', 'caller_is_xpc_launcher')
FLAGS = ('-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-fsanitize=address,undefined',
         '-fno-sanitize-recover=all')

MODEL = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t cs_launch_type_t;
enum { CS_LAUNCH_TYPE_NONE = 0, CS_LAUNCH_TYPE_SYSTEM_SERVICE = 1 };
#define IMGPF_EXEC 0x20
@defines@
struct image { const char *identity; bool platform; };
typedef struct proc { int pid; struct image image; } *proc_t;
struct _posix_spawnattr { cs_launch_type_t psa_launch_type; };
struct image_params { unsigned int ip_flags, ip_flags2; void *ip_px_sa; };
static int csproc_get_platform_binary(proc_t p) { return p->image.platform; }
static const char *csproc_get_identity(proc_t p) { return p->image.identity; }
__attribute__((unused)) static int proc_getpid(proc_t p) { return p->pid; }
@struct@
@getters@
@flags@
/* the consumers, each built against its own view of the structure */
cs_launch_type_t old_policy(const void *lcd);
void new_policy(launch_constraint_data_t lcd, int out[3]);
struct seen { int type, old_type, fact[3]; };

static struct seen
check_launch_constraints(struct image_params *imgp)
{
	struct _posix_spawnattr *psa = (struct _posix_spawnattr *) imgp->ip_px_sa;
@initializer@
	struct seen s;
	s.type = launch_constraint_data_get_launch_type(&lcd);
	s.old_type = old_policy(&lcd);
	new_policy(&lcd, s.fact);
	return s;
}

static struct seen
do_spawn(proc_t p, proc_t child, struct image next, struct _posix_spawnattr *psa)
{
	struct image_params params, *imgp = &params;
	memset(imgp, 0xa5, sizeof(*imgp));
	imgp->ip_flags = 0;
	imgp->ip_px_sa = psa;
@spawn@
	child->image = next;
	return check_launch_constraints(imgp);
}

static struct seen
do_exec(proc_t p, struct image next)
{
	struct image_params params, *imgp = &params;
	memset(imgp, 0xa5, sizeof(*imgp));
	imgp->ip_flags = IMGPF_EXEC;
	imgp->ip_px_sa = NULL;
@exec@
	p->image = next;
	return check_launch_constraints(imgp);
}

static int failures;
static void
expect(const char *what, struct seen s, int type, int is_exec, int platform, int launcher)
{
	bool ok = s.type == type && s.old_type == type && s.fact[0] == is_exec && s.fact[1] == platform && s.fact[2] == launcher;
	printf("%s %s: type %d/%d exec %d platform %d launcher %d\n", ok ? "ok  " : "FAIL", what, s.type, s.old_type,
	    s.fact[0], s.fact[1], s.fact[2]);
	failures += !ok;
}

int
main(void)
{
	const struct image launchd = {"com.apple.xpc.launchd", true}, proxy = {"com.apple.xpc.proxy", true};
	const struct image zsh = {"com.apple.zsh", true}, app = {"org.example.app", false};
	const struct image fake = {"com.apple.xpc.launchd", false}, fake_proxy = {"com.apple.xpc.proxy", false};
	const struct image unnamed = {NULL, true};
	struct _posix_spawnattr service = {CS_LAUNCH_TYPE_SYSTEM_SERVICE};
	struct proc one = {1, launchd}, child = {50, {0}}, p = {60, {0}}, late = {70, {0}};

	expect("launchd (1) spawns xpcproxy", do_spawn(&one, &child, proxy, &service), 1, 0, 1, 1);
	/* the matched later launch: the same process, now xpcproxy, replaces itself with the service, which then launches */
	expect("xpcproxy execs the service", do_exec(&child, app), 0, 1, 1, 1);
	expect("the service spawns later", do_spawn(&child, &late, zsh, NULL), 0, 0, 0, 0);
	expect("the service execs later", do_exec(&child, zsh), 0, 1, 0, 0);
	expect("and as zsh execs again", do_exec(&child, app), 0, 1, 1, 0);

	p.image = launchd;
	expect("launchd as another process", do_spawn(&p, &child, app, NULL), 0, 0, 1, 0);
	expect("launchd as another process execs", do_exec(&p, app), 0, 1, 1, 0);
	p.image = fake;
	expect("a third-party launchd identity", do_spawn(&p, &child, app, NULL), 0, 0, 0, 0);
	one.image = fake;
	expect("a third-party process 1", do_spawn(&one, &child, app, NULL), 0, 0, 0, 0);
	p.image = fake_proxy;
	expect("a third-party xpcproxy identity", do_exec(&p, app), 0, 1, 0, 0);
	p.image = unnamed;
	expect("a platform caller without an identity", do_spawn(&p, &child, app, &service), 1, 0, 1, 0);
	assert(sizeof(struct launch_constraint_data) == 4);
	return failures != 0;
}
'''

OLD_CONSUMER = r'''
#include <stdint.h>
struct launch_constraint_data { uint8_t launch_type; };
uint8_t old_policy(const void *lcd) { return ((const struct launch_constraint_data *)lcd)->launch_type; }
'''

NEW_CONSUMER = r'''
#include <stdbool.h>
struct launch_constraint_data;
bool launch_constraint_data_get_is_exec(struct launch_constraint_data *);
bool launch_constraint_data_get_caller_is_platform_binary(struct launch_constraint_data *);
bool launch_constraint_data_get_caller_is_xpc_launcher(struct launch_constraint_data *);
void
new_policy(struct launch_constraint_data *lcd, int out[3])
{
	out[0] = launch_constraint_data_get_is_exec(lcd);
	out[1] = launch_constraint_data_get_caller_is_platform_binary(lcd);
	out[2] = launch_constraint_data_get_caller_is_xpc_launcher(lcd);
}
'''


def hunks(patch):
    """{file: [(context of the @@ line, the lines after the change, the added lines)]}"""
    out, rows = {}, None
    for line in patch.read_text().splitlines():
        if line.startswith('+++ b/'):
            rows = out.setdefault(line[6:], [])
        elif line.startswith('@@ '):
            rows.append((line.split('@@', 2)[2].strip(), [], []))
        elif rows and line[:1] in (' ', '+') and not line.startswith('+++'):
            rows[-1][1].append(line[1:])
            if line[0] == '+':
                rows[-1][2].append(line[1:])
    return out


def only(items, what):
    items = list(items)
    if len(items) != 1:
        raise AssertionError(f'{what}: {len(items)} in the patch')
    return items[0]


def model(patch):
    files = hunks(patch)
    context, after, _ = only(files['bsd/kern/kern_cs.c'], 'kern_cs.c hunk')
    getters = 'cs_launch_type_t\n' + context + '\n' + '\n'.join(after)
    kernel = files['bsd/kern/kern_exec.c']
    text = '\n'.join(line for _, _, added in kernel for line in added)
    flags = only(re.findall(r'^static unsigned int\nexec_launch_caller_flags\(.*?^\}', text, re.S | re.M), 'caller flags')
    record = [(context, line) for context, _, added in kernel for line in added if 'imgp->ip_flags2 = ' in line]
    spawn = only((line for context, line in record if context.startswith('posix_spawn(')), 'the caller recorded by posix_spawn')
    execve = only((line for context, line in record if context.startswith('__mac_execve(')), 'the caller recorded by exec')
    structure = '\n'.join(only(files['osfmk/kern/cs_blobs.h'], 'cs_blobs.h hunk')[1])
    structure = only(re.findall(r'^struct launch_constraint_data \{.*?^typedef [^\n]*', structure, re.S | re.M), 'structure')
    hook = '\n'.join(only(files['security/mac_process.c'], 'mac_process.c hunk')[1])
    initializer = only(re.findall(r'^\t\tstruct launch_constraint_data lcd = \{.*?^\t\t\};', hook, re.S | re.M), 'initializer')
    defines = '\n'.join(line for line in files['bsd/sys/imgact.h'][0][2] if line.startswith('#define'))
    source = MODEL
    for name, value in (('defines', defines), ('struct', structure), ('getters', getters), ('flags', flags),
                        ('initializer', initializer), ('spawn', spawn), ('exec', execve)):
        source = source.replace(f'@{name}@', value)
    return source


class LaunchConstraintData(unittest.TestCase):
    def test_both_consumers_read_the_launch(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t)
            for name, text in (('model.c', model(PATCH)), ('old.c', OLD_CONSUMER), ('new.c', NEW_CONSUMER)):
                (t / name).write_text(text)
            subprocess.run([os.environ.get('CC', 'cc'), *FLAGS, '-o', t / 'model', t / 'model.c', t / 'old.c', t / 'new.c'],
                           check=True)
            got = subprocess.run([t / 'model'], capture_output=True, text=True)
            self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
            self.assertEqual(got.stdout.count('ok  '), 11, got.stdout)

    def test_the_getters_are_exported(self):
        exports = hunks(PATCH).get('config/Private.exports', [])
        added = [line for _, _, lines in exports for line in lines]
        self.assertEqual(added, [f'_launch_constraint_data_get_{name}' for name in GETTERS])

    def test_applies_to_the_source(self):
        if XNU is None:
            self.skipTest('no --xnu')
        subprocess.run(['git', '-C', XNU, '--git-dir=/dev/null', 'apply', '--check', PATCH], check=True, env=GIT_ENV)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--patch', type=Path)
    p.add_argument('--xnu', type=Path)
    a, rest = p.parse_known_args()
    PATCH = (a.patch or PATCH).resolve()
    XNU = a.xnu and a.xnu.resolve()
    unittest.main(argv=[sys.argv[0], *rest])
