#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline inventory, CPU oracles, comparison and isolated on-Piano ML regression runner."""
import argparse
import importlib.util
import json
import math
import os
from pathlib import Path
import platform
import sys
import tempfile

from cases import inventory, expected, inputs, compare
import discover
import frameworks
from measure import digest, isolate, verdict

HERE = Path(__file__).resolve().parent
NATIVE = ('Metal','MPS','MPSGraph','CI','Vision','CoreML')
MODELS = ('mlx-lm','llama.cpp')
PACKAGES = {'mlx': ['mlx'], 'torch': ['torch'], 'mlx-lm': ['mlx','mlx_lm','numpy'],
            'llama.cpp': ['llama_cpp','numpy']}
STATUS = ('pass','skip','mismatch','compile','crash','missing','backend_mismatch','uncollected',
          'disrupted','hang','not_run','submission','error','stale','below_target')


def dump(obj):
    return json.dumps(obj, sort_keys=True, allow_nan=False)


def tool_hash():
    return digest(b''.join(p.read_bytes() for p in sorted(HERE.iterdir())
                           if p.suffix in ('.py','.inc','.metal','.mm','.cpp')))


def files_for(c, plan):
    lib = c['framework']
    if lib in NATIVE:
        yield 'native', plan.get('native', HERE/'native')
    if lib in MODELS:
        yield lib, plan.get('models',{}).get(lib,{}).get('path')
    if lib == 'Vision':
        yield c['id'], plan.get('vision',{}).get(c['op'])
    if lib == 'CoreML':
        yield 'affine', plan.get('affine')
    if c['op'] == 'surface_url':
        yield 'surface', plan.get('surface')


def dependencies(c, plan):
    if c['suite'] == 'upstream':
        modules = ['mlx'] if c['collector'] in discover.PYTHON else []
    else:
        modules = list(PACKAGES.get(c['framework'], []))
        if c['op']=='gemm2048':
            modules.append('numpy')
    missing = [m for m in modules if not importlib.util.find_spec(m)]
    if c['suite']=='local':
        missing.extend(name for name,path in files_for(c,plan) if not path or not Path(path).exists())
        if c['framework'] in MODELS:
            spec = plan.get('models',{}).get(c['framework'],{})
            missing.extend(k for k in ('model','prompt_ids','tokens','quantization','atol','rtol')
                           if k not in spec)
            if not spec.get('prompt_ids') or spec.get('tokens',0)<1:
                missing.append('positive prefill and decode lengths')
        if c['op']=='gemm2048' and plan.get('samples',0)<1:
            missing.append('samples')
    return missing


def catalog(plan):
    local=inventory()
    doc=dict(tool_sha256=tool_hash(),plan_sha256=digest(dump(plan).encode()),local=local,upstream=[],
             sources={},missing=[],errors=[],exclusions=[],dependencies={},artifacts={},
             historical=dict(origin='8ba1bacd:docs/METAL.en.md',system_ops_approx=480,
                             pytorch_ops=17,mlx_ids=None))
    for c in local:
        missing=dependencies(c, plan)
        if missing:
            doc['dependencies'][c['id']]=missing
        for key,path in files_for(c,plan):
            if path and Path(path).exists() and key not in doc['artifacts']:
                doc['artifacts'][key]=artifact_hash(path)
        if c['framework'] in MODELS:
            spec=plan.get('models',{}).get(c['framework'],{})
            c.update({k:spec[k] for k in ('atol','rtol') if k in spec})
    kinds=set()
    for name,source in plan.get('sources',{}).items():
        family='Python' if source['collector'] in discover.PYTHON else 'native'
        kinds.add(family)
        data=discover.collect(source)
        for key in ('exclusions','missing','errors'):
            doc[key].extend(dict(source=name, detail=d) for d in data.get(key, []))
        for row in data['cases']:
            row['source']=name
            doc['sources'][name]=row.pop('fixtures')
            doc['upstream'].append(row)
    for family in ('Python','native'):
        if family not in kinds:
            doc['missing'].append(f'MLX {family} tests')
    return doc


def artifact_hash(path):
    return discover.provenance(dict(path=path, revision='', collector='', seed=0))['sha256']


def local_process(c, backend, plan, directory):
    name=c['framework']
    dest=directory/(backend+'.json')
    binary=directory/(backend+'.f32')
    if backend=='reference':
        selected='host'
    else:
        selected=backend
    if name in NATIVE and selected!='host':
        args=[str(plan.get('native',HERE/'native'))]
        d=inputs(c)
        if c['op']=='narrow6':
            d['packed']=list(frameworks.packed(d))
        spec=dict(c, inputs=d, backend=backend, plan=dict(plan, source=str(HERE/'kernels.metal')))
        with tempfile.TemporaryFile(dir=directory) as f:
            f.write(dump(spec).encode())
            f.seek(0)
            result, out, _=isolate(args,selected,plan['timeout'],stdin=f)
        if 'status' not in result:
            try:
                result.update(json.loads(out))
            except (ValueError,UnicodeError):
                result['status']='crash'
    else:
        spec=directory/(backend+'.request')
        spec.write_text(dump(dict(case=c,backend=backend,plan=plan,output=str(dest))))
        env=dict(os.environ, PYTHONHASHSEED=str(c['seed']), PYTORCH_ENABLE_MPS_FALLBACK='0')
        result, _, _=isolate([sys.executable,'-B',str(HERE/'runner.py'),'child',str(spec)],
                             selected,plan.get('timeout'),env=env)
        spec.unlink()
        if 'status' not in result:
            if dest.exists():
                result.update(json.loads(dest.read_text()))
            else:
                result['status']='crash'
    if result.get('returncode') and result['status']=='pass':
        result['status']='crash'
    if result['status']=='pass' and c['op'] in ('gemm2048','decode'):
        if not binary.is_file():
            result['status']='mismatch'
        else:
            result['binary_sha256']=discover.provenance(dict(path=binary, revision='', collector='', seed=0))['fixtures'][binary.name]
    result['backend']=backend
    return verdict(result)


def reference(c,directory):
    return local_process(c,'reference',{},directory)


def child(request):
    spec=json.loads(request.read_text())
    c, backend, plan=spec['case'],spec['backend'],spec['plan']
    dest=Path(spec['output'])
    try:
        if backend=='reference':
            result=dict(status='pass',outputs=expected(c),selected='scalar')
        elif c['op']=='gemm2048':
            result=frameworks.gemm(c,backend,plan,dest.with_suffix('.f32'))
        elif c['op']=='decode':
            result=frameworks.decode(c,backend,plan,dest.with_suffix('.f32'))
        elif c['framework']=='torch':
            result=frameworks.torch_case(c,backend)
        else:
            result=frameworks.mlx_case(c,backend)
        content=dump(result)
    except (ImportError,FileNotFoundError) as e:
        content=dump(dict(status='missing',error=str(e)))
    except Exception as e:
        status=discover.assertion_error(str(e)) if isinstance(e,(ValueError,AssertionError)) else 'error'
        if discover.assertion_error(str(e))=='compile':
            status='compile'
        content=dump(dict(status=status,error=str(e)))
    dest.write_text(content)


def pair(c,cpu,gpu,directory=None):
    for result in (cpu,gpu):
        if result['status'] not in ('pass','skip'):
            return dict(status=result['status'])
    if 'skip' in (cpu['status'],gpu['status']):
        return dict(status='skip')
    evidence=gpu.get('evidence',{})
    if (gpu.get('backend')!='gpu' or gpu.get('observation')!='pass' or
            evidence.get('pid')!=gpu.get('pid') or evidence.get('jobs',0)<=0):
        return dict(status='backend_mismatch')
    if c['suite']=='upstream':
        return dict(status='pass',comparison='upstream assertions on both backends')
    for k in ('shapes','dtypes','model','architecture','quantization','prompt_ids','token_count','version'):
        if k=='version' and cpu.get('selected')=='scalar':
            continue
        if cpu.get(k)!=gpu.get(k):
            return dict(status='mismatch',error=k)
    diff=compare(c,cpu['outputs'],gpu['outputs'])
    if c['op'] in ('gemm2048','decode'):
        outputs=cpu['outputs']
        size=(outputs['vocabulary'][0] if c['op']=='decode'
              else math.prod(outputs['shape'])*outputs['products'][0])
        if (directory/'cpu.f32').stat().st_size != size*4:
            return dict(status='mismatch',error='unexpected FP32 element count',expected=size)
        diff['binary']=frameworks.compare_file(directory/'cpu.f32',directory/'gpu.f32',
                                                 c['atol'],c['rtol'])
        diff['bad']+=diff['binary']['bad']
    return dict(diff,status='mismatch' if diff['bad'] else 'pass')


def counts(rows):
    result={}
    for row in rows:
        key='/'.join(row[k] for k in ('suite','framework','backend'))
        totals=result.setdefault(key,dict.fromkeys((*STATUS,'total','run'),0))
        totals['total']+=1
        status=row['status']
        totals[status]=totals.get(status,0)+1
        if status not in ('missing','not_run','uncollected','stale'):
            totals['run']+=1
    return result


def key(c):
    return c['source']+'::'+c['id'] if 'source' in c else c['id']


def attempt(c,backend,plan,doc,folder):
    if c['suite']=='upstream':
        source=plan['sources'][c['source']]
        result=discover.execute(dict(source,timeout=plan['timeout']),
                                dict(c,fixtures=doc['sources'][c['source']]),backend)
        return dict(result,backend=backend)
    for label,path in files_for(c,plan):
        if artifact_hash(path)!=doc['artifacts'].get(label):
            return dict(status='stale',backend=backend,error=label)
    scalar=c['framework'] in ('Metal','MPS','MPSGraph')
    if backend=='cpu' and scalar:
        return dict(reference(c,folder),backend='cpu')
    result=local_process(c,backend,plan,folder)
    if (result['status']=='pass' and backend=='cpu' and c['framework']=='Vision'
            and 'pixels' in result['outputs'] and not any(result['outputs']['pixels'])):
        result.update(status='missing',error='Vision control has no positive pixels')
    if result['status']=='pass' and c['op'] not in ('gemm2048','decode') and c['framework']!='Vision':
        result['oracle']=compare(c,expected(c),result['outputs'])
        if result['oracle']['bad']:
            result['status']='mismatch'
    return result


def run(plan,doc,root,ids):
    if tool_hash()!=doc['tool_sha256'] or digest(dump(plan).encode())!=doc['plan_sha256']:
        raise ValueError('stale tool or plan, regenerate inventory')
    (root/'inventory.json').write_text(dump(doc)+'\n')
    cases=doc['local']+doc['upstream']
    selected=[c for c in cases if not ids or key(c) in ids]
    absent=sorted(set(ids)-set(map(key,selected)))
    summary=dict(selected=len(selected)+len(absent),uncollected=absent,
                 missing=doc['missing'],errors=doc['errors'],exclusions=doc['exclusions'],
                 historical=doc['historical'],
                 pair={k:plan.get(k) for k in ('direct','kernel','compiler')},
                 tool_sha256=doc['tool_sha256'],os=platform.platform(),artifacts=doc['artifacts'])
    rows=[]
    stop=None
    with (root/'results.jsonl').open('x') as log:
        for c in selected:
            meta=dict(id=key(c),suite=c['suite'],framework=c['framework'])
            folder=root/digest(key(c).encode())
            folder.mkdir()
            missing=dependencies(c,plan)
            missing.extend(k for k in ('direct','kernel','compiler','timeout') if not plan.get(k))
            if stop:
                cpu,gpu=[dict(status='not_run',backend=b) for b in ('cpu','gpu')]
            elif missing:
                cpu,gpu=[dict(status='missing',error=missing,backend=b) for b in ('cpu','gpu')]
            else:
                cpu=attempt(c,'cpu',plan,doc,folder)
                gpu=(attempt(c,'gpu',plan,doc,folder) if cpu['status'] in ('pass','skip')
                     else dict(status='not_run',backend='gpu'))
            diff=pair(c,cpu,gpu,folder)
            if diff['status']=='mismatch' and gpu['status']=='pass' and cpu['status']=='pass':
                gpu['status']='mismatch'
            if diff['status']=='pass' and c['op'] in ('gemm2048','decode'):
                threshold=target(c,plan,gpu)
                diff['target']=threshold
                if threshold and gpu['timing']['rate']<threshold:
                    diff['status']='below_target'
            for result in (cpu,gpu,dict(diff,backend='pair')):
                path=folder/(result['backend']+'.json')
                path.write_text(dump(result))
                row=dict(meta,artifact=str(path.relative_to(root)),
                         **{k:v for k,v in result.items() if k!='outputs'})
                rows.append(row)
                print(dump(row),file=log,flush=True)
                if result['status'] not in ('pass','skip','missing','not_run','below_target'):
                    stop=stop or meta['id']
    milestones={'torch.train','mlx.gemm2048','mlx-lm.decode','llama.cpp.decode'}
    checks={row['id']:row['status'] for row in rows
            if row['backend']=='pair' and row['id'] in milestones}
    summary.update(counts=counts(rows),stopped_at=stop,checks=checks)
    (root/'summary.json').write_text(dump(summary)+'\n')
    return summary


def target(c,plan,gpu):
    if c['op']=='gemm2048':
        return 286
    spec=plan['models'][c['framework']]
    quant=gpu.get('quantization')
    if (c['framework']=='mlx-lm' and gpu.get('architecture')=='qwen3'
            and '0.6b' in spec['model'].lower() and isinstance(quant,dict) and quant.get('bits')==4):
        return 75
    return None


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    commands=parser.add_subparsers(dest='action',required=True)
    for action in ('list','run'):
        p=commands.add_parser(action)
        p.add_argument('--plan',type=Path,required=action=='run')
        if action=='run':
            p.add_argument('--inventory',type=Path,required=True)
            p.add_argument('--output',type=Path,required=True)
            p.add_argument('--id',action='append',default=[])
    for action in ('oracle','compare'):
        p=commands.add_parser(action)
        p.add_argument('id')
        if action=='compare':
            p.add_argument('observed',type=Path)
    commands.add_parser('child').add_argument('request',type=Path)
    args=parser.parse_args()
    if args.action=='child':
        child(args.request)
        return 0
    if args.action in ('oracle','compare'):
        c=next((c for c in inventory() if c['id']==args.id),None)
        if not c or c['framework']=='Vision' or c['op'] in ('decode','gemm2048'):
            parser.error('select a local scalar oracle ID from list')
        if args.action=='oracle':
            print(dump(dict(c,inputs=inputs(c),outputs=expected(c))))
            return 0
        result=compare(c,expected(c),json.loads(args.observed.read_text())['outputs'])
        print(dump(result))
        return int(bool(result['bad']))
    plan=json.loads(args.plan.read_text()) if args.plan else {}
    if args.action=='list':
        doc=catalog(plan)
        print(dump(doc))
        return int(bool(doc['errors']))
    doc=json.loads(args.inventory.read_text())
    args.output.mkdir(parents=True,exist_ok=False)
    result=run(plan,doc,args.output,args.id)
    print(dump(result))
    partial=((not args.id and result['missing']) or result['errors'] or result['uncollected']
             or any(v!='pass' for v in result['checks'].values()))
    return int(bool(partial or any(row['total']!=row['pass']+row['skip']
                                  for row in result['counts'].values())))


if __name__=='__main__':
    sys.exit(main())
