# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the registered decoder controls with a host stand-in for XNU's sysctl ABI."""
import os
from pathlib import Path
import subprocess
import sys

video = Path(__file__).resolve().parents[1]
build = Path(sys.argv[1])
source = (video / 'PianoVideoSysctl.cpp').read_text()


def section(first, end):
    start = source.index(first)
    return source[start:source.index(end, start)]


unit = build / 'decode_controls.cpp'
unit.write_text('''
#define KERNEL 1
#include "VideoDecodeControls.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
struct sysctl_req { int *newptr; int output, error; void *oldptr = (void *)1; };
struct sysctl_oid { const char *name; int (*handler)(sysctl_oid *,void *,int,sysctl_req *); };
static bool root = false;
void *IOMallocData(size_t n){return std::malloc(n);}
void IOFreeData(void *p,size_t){std::free(p);}
int kauth_cred_get(){return 0;}
bool kauth_cred_issuser(int){return root;}
int sysctl_handle_int(sysctl_oid *,int *value,int,sysctl_req *req){
  req->output=*value;
  if(req->newptr)*value=*req->newptr;
  return req->error;
}
constexpr int CTLTYPE_INT=1, CTLFLAG_RW=2, CTLTYPE_STRING=4, CTLFLAG_RD=8;
sysctl_oid gLatencyOid;
void piano_video_latency_report(char *out,unsigned long size){std::snprintf(out,size,"timing");}
int SYSCTL_OUT(sysctl_req *req,const char *out,unsigned long size){
  if(!out)return req->error;
  assert(size==7 && !std::strcmp(out,"timing"));return req->error;
}
void directOid(sysctl_oid &oid,const char *name,int flags,const char *fmt,const char *,decltype(oid.handler) handler){
  if(&oid==&gLatencyOid) assert(flags==(CTLTYPE_STRING|CTLFLAG_RD) && !std::strcmp(fmt,"A"));
  else assert(flags==(CTLTYPE_INT|CTLFLAG_RW) && !std::strcmp(fmt,"I"));
  oid={name,handler};
}
''' + section('namespace pianovideo {', '// Direct output')
    + section('struct sysctl_oid gDecodeQuietOid', 'int avcWideHandler')
    + section('int latencyHandler(', 'int vtStateHandler(')
    + '\nint main(){\n' + section('  directOid(gDecodeWideOid', '  directOid(gVtPipelineOid')
    + section('    directOid(gLatencyOid', '    directOid(gVtTimingOid') + '''
  assert(!std::strcmp(gDecodeQuietOid.name,"piano_video_quiet"));
  assert(!std::strcmp(gDecodeWideOid.name,"piano_video_wide_decode"));
  sysctl_oid *controls[]={&gDecodeQuietOid,&gDecodeWideOid,&gDecodeHevcL61Oid};
  for (int i=0;i<3;++i) {
    auto &oid=*controls[i];
    constexpr int maximum=1; int value=maximum;
    sysctl_req read{}, write{&value,0,0};
    root=false;
    assert(!oid.handler(&oid,nullptr,0,&read) && read.output==(i!=2));
    assert(oid.handler(&oid,nullptr,0,&write)==EPERM);
    root=true;
    for(value=0;value<=maximum;++value){
      assert(!oid.handler(&oid,nullptr,0,&write));
      assert(!oid.handler(&oid,nullptr,0,&read) && read.output==value);
    }
    assert(oid.handler(&oid,nullptr,0,&write)==EINVAL);
    value=-1;assert(oid.handler(&oid,nullptr,0,&write)==EINVAL);
    value=0;write.error=EFAULT;assert(oid.handler(&oid,nullptr,0,&write)==EFAULT);
    assert(!oid.handler(&oid,nullptr,0,&read) && read.output==maximum);
  }
  assert(!std::strcmp(gLatencyOid.name,"piano_video_timing"));
  sysctl_req read{};int value=1;sysctl_req write{&value,0,0};
  // W-637: Piano Monitor reads it as the user; for root alone it was in no problem report.
  for(int who=0;who<2;++who){
    root=who;assert(!gLatencyOid.handler(&gLatencyOid,nullptr,0,&read));
    assert(gLatencyOid.handler(&gLatencyOid,nullptr,0,&write)==EPERM);
  }
  read.error=EFAULT;assert(gLatencyOid.handler(&gLatencyOid,nullptr,0,&read)==EFAULT);
  std::puts("decode sysctls PASS: three controls and read-only latency text for every user, defaults, bounds and copy errors");
}
''')
binary = build / 'decode_controls_host'
checks = ['-O2'] if os.environ.get('PIANO_VIDEO_HOST_RELEASE') == '1' else [
    '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', *checks,
                '-I', str(video), str(unit), '-o', str(binary)], check=True)
subprocess.run([str(binary)], check=True)
