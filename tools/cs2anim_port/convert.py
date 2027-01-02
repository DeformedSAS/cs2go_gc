#!/usr/bin/env python3
"""Put CS2 player animations into a Crowbar-decompiled CS:GO animset.

usage: python convert.py <cs2_decomp_animset_ct> <decomp_animset_ct> <out_dir> [<cs2_fallback_dir>]

Copies the CS:GO folder to <out_dir>, then overwrites the SMDs that have a CS2 equivalent.
Frame counts are kept, so the QC (events, ikrules, walkframes) needs no edits.
Animations the QC builds as deltas (subtract) are left alone. No third-party packages needed.
"""
import glob, math, os, re, shutil, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dmx

# ---- maths: 3x3 rotations, SMD euler order is Rz*Ry*Rx -------------------
def mul(a, b): return [[sum(a[i][k] * b[k][j] for k in range(3)) for j in range(3)] for i in range(3)]
def mv(a, v): return [sum(a[i][k] * v[k] for k in range(3)) for i in range(3)]
def qm(q):
    x, y, z, w = q
    return [[1-2*(y*y+z*z), 2*(x*y-z*w), 2*(x*z+y*w)],
            [2*(x*y+z*w), 1-2*(x*x+z*z), 2*(y*z-x*w)],
            [2*(x*z-y*w), 2*(y*z+x*w), 1-2*(x*x+y*y)]]
def em(e):
    cx, cy, cz = (math.cos(a) for a in e); sx, sy, sz = (math.sin(a) for a in e)
    return mul([[cz,-sz,0],[sz,cz,0],[0,0,1]], mul([[cy,0,sy],[0,1,0],[-sy,0,cy]], [[1,0,0],[0,cx,-sx],[0,sx,cx]]))
def me(m):
    y = math.asin(max(-1, min(1, -m[2][0])))
    if abs(m[2][0]) < 0.999999:
        return (math.atan2(m[2][1], m[2][2]), y, math.atan2(m[1][0], m[0][0]))
    return (math.atan2(-m[1][2], m[1][1]), y, 0.0)
TO_SMD = [[0,1,0],[-1,0,0],[0,0,1]]        # DMX faces +x, CS:GO animation SMDs face -y

# CS2 builds these four right-side bones on different axes (measured from both bind
# poses). csgo_world = cs2_world * AXES[bone]; every other bone matches.
I3 = [[1,0,0],[0,1,0],[0,0,1]]
AXES = {'arm_upper_r': [[-1,0,0],[0,1,0],[0,0,-1]],
        'arm_lower_r': [[-1,0,0],[0,0,1],[0,1,0]],
        'leg_upper_r': [[-1,0,0],[0,0,1],[0,1,0]],
        'leg_lower_r': [[-1,0,0],[0,0,1],[0,1,0]]}
def tr(m): return [list(r) for r in zip(*m)]

# ---- SMD -----------------------------------------------------------------
def read_smd(path):
    names, parents, frames, mode = {}, {}, [], None
    for line in open(path, encoding='utf-8', errors='replace'):
        s = line.strip()
        if s in ('nodes', 'skeleton', 'triangles'): mode = s; continue
        if s == 'end': mode = None; continue
        if mode == 'nodes':
            m = re.match(r'(\d+)\s+"(.*)"\s+(-?\d+)', s)
            names[int(m[1])] = m[2]; parents[int(m[1])] = int(m[3])
        elif mode == 'skeleton':
            if s.startswith('time'): frames.append(dict(frames[-1]) if frames else {}); continue
            p = s.split(); frames[-1][int(p[0])] = ([float(v) for v in p[1:4]], [float(v) for v in p[4:7]])
    return names, parents, frames

def write_smd(path, names, parents, frames):
    with open(path, 'w', newline='\r\n') as f:
        f.write('version 1\nnodes\n')
        for i in sorted(names): f.write('  %d "%s" %d\n' % (i, names[i], parents[i]))
        f.write('end\nskeleton\n')
        for t, fr in enumerate(frames):
            f.write('  time %d\n' % t)
            for i in sorted(fr):
                f.write('    %d %s\n' % (i, ' '.join('%.6f' % v for v in fr[i][0] + list(fr[i][1]))))
        f.write('end\n')

# ---- CS2 DMX -------------------------------------------------------------
class Anim:
    def __init__(self, path):
        self.pos, self.rot, self.rp, self.ro, self.n = {}, {}, None, None, 1
        for c in dmx.load(path):
            if c['_type'] != 'DmeChannel' or not c.get('toElement'): continue
            vals = c['log']['layers'][0]['values']
            if not vals: continue
            self.n = max(self.n, len(vals))
            bone, attr = c['toElement']['_name'].lower(), c['toAttribute']
            if bone == '':
                if attr == 'position': self.rp = vals
                else: self.ro = vals
            else:
                (self.pos if attr == 'position' else self.rot)[bone] = vals

def at(v, i): return v[min(i, len(v) - 1)]

def pose(cs2, i, base, names, parents):
    """One SMD frame: CS2 frame i where CS2 has the bone, otherwise the CS:GO frame."""
    out = {}
    for b, (p, r) in base.items():
        key = names[b].lower()
        if key in ('lean_root', 'cam_driver') or (key not in cs2.pos and key not in cs2.rot):
            out[b] = (list(p), list(r)); continue
        np_ = list(at(cs2.pos[key], i)) if key in cs2.pos else None
        nr = qm(at(cs2.rot[key], i)) if key in cs2.rot else None
        if parents[b] == -1:                       # pelvis: add root track, turn into SMD space
            ro = qm(at(cs2.ro, i)) if cs2.ro else [[1,0,0],[0,1,0],[0,0,1]]
            rp = at(cs2.rp, i) if cs2.rp else (0, 0, 0)
            if np_: np_ = mv(TO_SMD, [a + c for a, c in zip(mv(ro, np_), rp)])
            if nr: nr = mul(TO_SMD, mul(ro, nr))
        else:                                      # re-express in CS:GO's bone axes
            cp = tr(AXES.get(names[parents[b]].lower(), I3))
            if np_: np_ = mv(cp, np_)
            if nr: nr = mul(cp, nr)
        if nr: nr = mul(nr, AXES.get(key, I3))
        out[b] = (np_ or list(p), me(nr) if nr else list(r))
    return out

def world_rot(frame, parents, b):
    m = em(frame[b][1])
    while parents[b] != -1:
        b = parents[b]; m = mul(em(frame[b][1]), m)
    return m

def aim_distance(a, b, parents, ids):
    d = 0.0
    for i in ids:
        ma, mb = world_rot(a, parents, i), world_rot(b, parents, i)
        tr = sum(ma[r][c] * mb[r][c] for r in range(3) for c in range(3))
        d += math.degrees(math.acos(max(-1, min(1, (tr - 1) / 2))))
    return d / max(1, len(ids))

def angle(ma, mb):
    t = sum(ma[r][c] * mb[r][c] for r in range(3) for c in range(3))
    return math.acos(max(-1, min(1, (t - 1) / 2)))

def slerp(a, b, t):
    d = mul(tr(a), b); th = angle(I3, d)
    if th < 1e-5 or th > math.pi - 1e-3: return b if t > 0.5 else a
    k = [d[2][1] - d[1][2], d[0][2] - d[2][0], d[1][0] - d[0][1]]
    l = math.sqrt(sum(v * v for v in k)); x, y, z = (v / l for v in k)
    s = math.sin(th * t / 2)
    return mul(a, qm((x * s, y * s, z * s, math.cos(th * t / 2))))

def aim_cell(cs2, smd, names, parents, frames):
    """CS2's 90x90 sheets are a 3x3 grid (down/mid/up x left/centre/right). Their sweep is
    wider than CS:GO's, so blend from the CS2 centre only as far as the CS:GO cell goes."""
    m = re.match(r'(.*_aim_)(dvert|mid|uvert)_(left|center|right)\.smd$', os.path.basename(smd))
    if not m or cs2.n < 9: return None
    centre_smd = os.path.join(os.path.dirname(smd), m[1] + 'mid_center.smd')
    ref = read_smd(centre_smd)[2][0]
    k = ('dvert', 'mid', 'uvert').index(m[2]) * 3 + ('left', 'center', 'right').index(m[3])
    hand = next(b for b in names if names[b].lower() == 'weapon_hand_r')
    full, mid = pose(cs2, k, frames[0], names, parents), pose(cs2, 4, frames[0], names, parents)
    want = angle(world_rot(ref, parents, hand), world_rot(frames[0], parents, hand))
    have = angle(world_rot(mid, parents, hand), world_rot(full, parents, hand))
    t = min(1.0, want / have) if have > 1e-3 else 1.0
    out = []
    for fr in frames:
        a, b = pose(cs2, 4, fr, names, parents), pose(cs2, k, fr, names, parents)
        out.append({i: ([u + (v - u) * t for u, v in zip(a[i][0], b[i][0])],
                        me(slerp(em(a[i][1]), em(b[i][1]), t))) for i in a})
    return out, (k, t)

# ---- which CS2 clip replaces which CS:GO SMD -----------------------------
WEAPON = {'rifle':'rifl', 'pistol':'pstl', 'smg':'smg', 'shotgun':'shot', 'sniper':'snip', 'heavy':'mach',
          'knife':'knif', 'grenade':'gren', 'c4':'c4', 'shield':'shield'}
def candidates(name):
    n = name.lower()
    m = re.match(r'a_move_(?:c4_|grenade_|knife_)?(run|walk|crouchwalk)(n|ne|e|se|s|sw|w|nw)$', n)
    if m:
        kind = {'run':'sh_run_fast_2step_', 'walk':'walk_2step_fast_', 'crouchwalk':'sh_crouch_tall_2step_'}[m[1]]
        return [kind + m[2]], 'loop'
    m = re.match(r'(\w+?)_aim_(crouch_idle|crouch_moving|idle|walk|run)_aim_', n)
    if m and m[1] in WEAPON:
        w, st = WEAPON[m[1]], m[2]
        stance = 'crouch' if st.startswith('crouch') else 'stand'
        suffix = {'run':'_moving', 'walk':'_walk', 'crouch_moving':'_moving'}.get(st, '')
        c = ['sh_%s_%s_aim%s_90x90' % (w, stance, suffix)]
        if suffix == '_walk': c.append('sh_%s_stand_aim_moving_90x90' % w)
        c.append('sh_%s_%s_aim_90x90' % (w, stance))
        return c, 'aim'
    m = re.match(r'(\w+?)_reload(?:_(start|loop|end))?(_crouch)?(_moving)?$', n)
    if m and m[1] in WEAPON:
        w, part = WEAPON[m[1]], ('_%s_edit' % m[2] if m[2] else '')
        c = ['sh_%s_crouch_reload%s' % (w, part)] if m[3] else []
        return c + ['sh_%s_stand_reload%s' % (w, part)], 'once'
    if n.startswith('a_parachute_'): return [n[2:]], 'loop'
    if n.startswith('a_ladder'):
        return [], 'loop'       # CS2 ladder clips use another naming scheme, not mapped
    extra = {'land_heavy':'sh_land_onspot_heavy', 'land_heavy_crouch':'sh_land_onspot_heavy_crouched',
             'flashed':'sh_stand_flashed', 'flashed_crouch':'sh_crouch_flashed'}
    if n in extra: return [extra[n]], 'once'
    m = re.match(r'(rifle|pistol)_deploy(_02|_03)?$', n)
    if m: return ['sh_%s_deploy%s' % ({'rifle':'rifl'}.get(m[1], m[1]), m[2] or '')], 'once'
    return [], None

def delta_smds(qc):
    """SMD stems used by a block that subtracts / is delta, or is the reference for one."""
    text = open(qc, encoding='utf-8', errors='replace').read()
    bad = set()
    for m in re.finditer(r'\$(?:animation|sequence)\s+"([^"]+)"[^{]*?(?:"([^"]+\.smd)")?\s*\{(.*?)\n\}', text, re.S):
        body = m[3]
        if re.search(r'^\s*(subtract|delta)\b', body, re.M):
            for s in [m[2] or ''] + re.findall(r'"([^"]+\.smd)"', body):
                if s: bad.add(os.path.splitext(s.replace('\\', '/').split('/')[-1])[0].lower())
    return bad

# ---- resampling ----------------------------------------------------------
def loop_map(cs2, frames, names, parents):
    """Frame indices that tile the CS2 cycle over the CS:GO length, with feet in phase."""
    period, n = max(1, cs2.n - 1), len(frames)
    cycles = max(1, round((n - 1) / period))
    feet = [b for b in names if names[b].lower() in ('leg_upper_l', 'leg_upper_r', 'leg_lower_l', 'leg_lower_r')]
    cand = []
    for i in range(period):
        p = pose(cs2, i, frames[0], names, parents)
        cand.append(aim_distance(p, frames[0], parents, feet))
    shift = cand.index(min(cand))
    out = []
    for f in range(n):
        t = f * cycles * period / max(1, n - 1) + shift
        out.append((int(round(t)) % period, int(round(t)) // period))
    return out, shift

def convert(cs2, smd, mode):
    names, parents, frames = read_smd(smd)
    if mode == 'aim':
        r = aim_cell(cs2, smd, names, parents, frames)
        if not r: return None
        return names, parents, r[0], r[1]
    if mode == 'loop' and len(frames) > 1:
        idx, shift = loop_map(cs2, frames, names, parents)
        root = [b for b in names if parents[b] == -1 and names[b].lower() == 'pelvis']
        out = []
        first = None
        for f, (i, cyc) in enumerate(idx):
            fr = pose(cs2, i, frames[f], names, parents)
            if cs2.rp and root:                    # keep travelling across repeated cycles
                per = mv(TO_SMD, [a - b for a, b in zip(at(cs2.rp, cs2.n - 1), cs2.rp[0])])
                p = [a + cyc * b for a, b in zip(fr[root[0]][0], per)]
                first = first or mv(TO_SMD, at(cs2.rp, shift))
                fr[root[0]] = ([a - b for a, b in zip(p, first)], fr[root[0]][1])
            out.append(fr)
        return names, parents, out, None
    n = len(frames)
    return names, parents, [pose(cs2, int(round(f * (cs2.n - 1) / max(1, n - 1))), frames[f], names, parents)
                            for f in range(n)], None

def main():
    if len(sys.argv) < 4: sys.exit(__doc__)
    cs2_dirs = [sys.argv[1]] + sys.argv[4:]
    src, out = sys.argv[2], sys.argv[3]
    clips = {}
    for d in cs2_dirs:
        for f in glob.glob(os.path.join(d, '*.dmx')):
            clips.setdefault(re.sub(r'^animset_(ct|t)_', '', os.path.basename(f))[:-4].lower(), f)
    shutil.copytree(src, out, dirs_exist_ok=True)
    qc = glob.glob(os.path.join(src, '*.qc'))[0]
    skip = delta_smds(qc)
    done, cache, report = 0, {}, []
    for smd in sorted(glob.glob(os.path.join(src, '*_anims', '*.smd'))):
        stem = os.path.basename(smd)[:-4]
        if stem.lower() in skip or 'corrective' in stem: continue
        names_, mode = candidates(stem)
        hit = next((c for c in names_ if c in clips), None)
        if not hit: continue
        if hit not in cache: cache[hit] = Anim(clips[hit])
        result = convert(cache[hit], smd, mode)
        if not result: continue
        n, p, frames, info = result
        write_smd(os.path.join(out, os.path.relpath(smd, src)), n, p, frames)
        done += 1
        report.append('%s <- %s%s' % (stem, hit, '  (frame %d, blend %.2f)' % info if info else ''))
    open(os.path.join(out, 'converted.txt'), 'w').write('\n'.join(report) + '\n')
    print('converted %d SMDs, skipped %d delta sources; see converted.txt' % (done, len(skip)))

if __name__ == '__main__':
    main()
