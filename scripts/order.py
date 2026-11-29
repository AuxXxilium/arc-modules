#!/usr/bin/env python3
"""Write modules.order (and a modprobe.d snippet) for one target's package.

depmod ranks the modules that claim the same alias by modules.order, and
modprobe <modalias> loads them in that rank: the first one that binds the
device has it. Without an order of our own the rank is the alphabet (what
arc's eudev addon wrote before), so which of two drivers for one device
wins is an accident of their names.

The order written here, one flat "<name>.ko" per line (the package and the
module trees arc builds from it are flat; update/ is merged into the top
level or deleted before depmod runs):

  1. every module of the official kernel, in the kernel's own order (the dev
     toolkit's modules.order): DSM's own modules keep their rank, whether
     this package ships them or DSM has them on its system partition,
  2. the modules this package adds, by name,
  3. then config/order.conf: each rule puts its winners before its losers
     (a stable topological sort, so nothing else moves). A rule tagged
     "dsm" may name a module this package and the kernel do not have (one
     of DSM's own out-of-tree modules): it is listed as a placeholder at the
     loser's rank, which depmod skips where there is no such file.

modules.order alone does not stop a fallback driver that is loaded for one
device from taking another device it also claims before that device's own
driver is loaded (modprobe loads every module of an alias, and a driver
binds every matching unbound device when it registers). A rule tagged
"softdep" therefore also writes "softdep <loser> pre: <winners>" into
modprobe.d/arc-modules.conf, so the winners always load first; kmod skips a
softdep module that is not there.

Every alias two different modules can both match (this package against
itself and against the official kernel's modules.alias, and, with --dsm,
against DSM module trees) must be decided: both modules official (the
kernel's order decides) or a rule naming the pair. An undecided conflict is
an error, so a new one gets a rule before it ships.

usage: order.py --out DIR --toolkit DIR --rules FILE [--linux DIR] [--dsm DIR ...] [--check]
  --toolkit  the dev toolkit's module folder (modules.order; modules.alias
             where it has one, the 4.4 toolkits)
  --linux    the built kernel tree: aliases of the official modules
  --dsm      a DSM module tree (modules.alias of one model, arc-dsm)
  --check    only check DIR's modules.order and snippet against a fresh
             computation, write nothing
"""
import argparse
import fnmatch
import functools
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kmod  # noqa: E402

SNIPPET = os.path.join('modprobe.d', 'arc-modules.conf')


def norm(n):
    return n.replace('-', '_')


# --------------------------------------------------------------------------
# alias patterns

STAR = 'STAR'


@functools.lru_cache(maxsize=None)
def tokens(p):
    out, i = [], 0
    while i < len(p):
        c = p[i]
        if c == '*':
            if not out or out[-1] != STAR:
                out.append(STAR)
            i += 1
        elif c == '?':
            out.append(None)
            i += 1
        elif c == '[' and p.find(']', i + 2) > 0:
            j = p.find(']', i + 2)
            body, s, k = p[i + 1:j], set(), 0
            neg = body[:1] in ('!', '^')
            if neg:
                body = body[1:]
            while k < len(body):
                if k + 2 < len(body) and body[k + 1] == '-':
                    s.update(chr(x).upper() for x in range(ord(body[k]), ord(body[k + 2]) + 1))
                    k += 3
                else:
                    s.add(body[k].upper())
                    k += 1
            if neg:
                s = {chr(x) for x in range(32, 127)} - s
            out.append(frozenset(s))
            i = j + 1
        else:
            out.append(frozenset(c.upper()))
            i += 1
    return tuple(out)


def intersect(p, q):
    """Whether some string matches both glob patterns."""
    a, b = tokens(p), tokens(q)
    n, m = len(a), len(b)

    @functools.lru_cache(maxsize=None)
    def f(i, j):
        if i == n and j == m:
            return True
        if i < n and a[i] == STAR:
            return f(i + 1, j) or (j < m and f(i, j + 1))
        if j < m and b[j] == STAR:
            return f(i, j + 1) or (i < n and f(i + 1, j))
        if i < n and j < m and (a[i] is None or b[j] is None or a[i] & b[j]):
            return f(i + 1, j + 1)
        return False
    return f(0, 0)


PCI = re.compile(r'^pci:v(.*?)d(.*?)sv(.*?)sd(.*?)bc(.*?)sc(.*?)i(.*)$')
USB = re.compile(r'^usb:v(.*?)p(.*?)d(.*?)dc(.*?)dsc(.*?)dp(.*?)ic(.*?)isc(.*?)ip(.*?)in(.*)$')


def fields(p):
    for rx in (PCI, USB):
        m = rx.match(p)
        if m:
            return [g or '*' for g in m.groups()]
    return [p]


def subsumes(x, y):
    fx, fy = fields(x), fields(y)
    return len(fx) == len(fy) and all(fnmatch.fnmatchcase(b.upper(), a.upper()) for a, b in zip(fx, fy))


def same_device(pa, pb):
    """Whether one real device matches both patterns for certain: they
    overlap and one contains the other. An id without a class against a
    class without an id (or two ACPI ids one device could both carry) only
    overlap in theory and do not count."""
    fa, fb = fields(pa), fields(pb)
    if len(fa) != len(fb):
        return False
    if not all(intersect(x, y) for x, y in zip(fa, fb)):
        return False
    return subsumes(pa, pb) or subsumes(pb, pa)


def relevant(p):
    # device aliases only: of: (device tree), cpu: (feature autoload, all of
    # them load) and plain names (fs-*, net-pf-*, char-major-*) are no
    # driver-to-device choice
    return ':' in p and not p.startswith(('of:', 'cpu:', 'x86cpu:'))


def prefix(p):
    for k, c in enumerate(p):
        if c in '*?[':
            return p[:k].upper()
    return p.upper()


def conflicts(left, right):
    """{(a, b): (pa, pb)} for modules a of left and b of right (different
    names) with a device both can claim. left/right: {name: [aliases]}."""
    buckets, short = {}, []
    for mb, als in right.items():
        for pb in als:
            if relevant(pb):
                e = (prefix(pb), pb, mb)
                (buckets.setdefault(e[0][:13], []) if len(e[0]) >= 13 else short).append(e)
    out = {}
    for ma, als in left.items():
        for pa in als:
            if not relevant(pa):
                continue
            la = prefix(pa)
            cands = list(short)
            if len(la) >= 13:
                cands += buckets.get(la[:13], [])
            else:
                cands += [e for k, v in buckets.items() if k.startswith(la) for e in v]
            for lb, pb, mb in cands:
                if norm(ma) == norm(mb) or (mb, ma) in out or (ma, mb) in out:
                    continue
                if (la.startswith(lb) or lb.startswith(la)) and same_device(pa, pb):
                    out[(ma, mb)] = (pa, pb)
    return out


def alias_file(path):
    mods = {}
    for line in open(path, errors='replace'):
        parts = line.split()
        if len(parts) == 3 and parts[0] == 'alias':
            mods.setdefault(parts[2], []).append(parts[1])
    return mods


# --------------------------------------------------------------------------
# rules

def load_rules(path):
    """[(winners, losers, options, line)]; '<w>... > <l>... [: opt ...]'."""
    rules = []
    for n, raw in enumerate(open(path), 1):
        line = raw.split('#')[0].strip()
        if not line:
            continue
        body, _, opts = line.partition(':')
        if '>' not in body:
            raise SystemExit(f'{path}:{n}: no ">" in "{line}"')
        w, _, l = body.partition('>')
        w, l, o = w.split(), l.split(), set(opts.split())
        if not w or not l or o - {'softdep', 'dsm'}:
            raise SystemExit(f'{path}:{n}: cannot read "{line}"')
        rules.append((w, l, o, n))
    return rules


def compute(o):
    shipped = {}
    for d in (o.out, os.path.join(o.out, 'update')):
        if os.path.isdir(d):
            for f in sorted(os.listdir(d)):
                if f.endswith('.ko'):
                    shipped.setdefault(f[:-3], []).append(os.path.join(d, f))
    official = []
    for line in open(os.path.join(o.toolkit, 'modules.order')):
        line = line.strip()
        if line.endswith('.ko'):
            m = os.path.basename(line)[:-3]
            if m not in official:
                official.append(m)
    off_set = set(official)
    by_norm = {norm(m): m for m in list(shipped) + official}

    rules = load_rules(o.rules)
    # the rank before the rules: kernel order, then ours by name
    names = official + sorted(m for m in shipped if m not in off_set)
    rank = {m: i for i, m in enumerate(names)}
    known = set(names)

    edges, softdeps, used, placeholders = {}, {}, [], []
    for w, l, opts, n in rules:
        res = lambda xs: [by_norm.get(norm(x), x) for x in xs]  # noqa: E731
        w, l = res(w), res(l)
        wp, lp = [x for x in w if x in known], [x for x in l if x in known]
        if 'dsm' in opts:
            # one of DSM's own modules: its rank is next to what it beats
            for x in w:
                if x not in known and lp:
                    rank[x] = min(rank[y] for y in lp) - 0.5
                    known.add(x)
                    placeholders.append(x)
                    wp.append(x)
            for x in l:
                if x not in known and wp:
                    rank[x] = max(rank[y] for y in wp) + 0.5
                    known.add(x)
                    placeholders.append(x)
                    lp.append(x)
        if not wp or not lp:
            continue
        used.append(n)
        for a in wp:
            for b in lp:
                edges.setdefault(a, set()).add(b)
        if 'softdep' in opts:
            for b in lp:
                if b in shipped or b in off_set:
                    s = softdeps.setdefault(b, [])
                    s += [a for a in wp if a not in s]

    # stable topological sort: the lowest rank whose winners are all placed
    pending = sorted(known, key=lambda m: rank[m])
    indeg = {m: 0 for m in pending}
    for a, bs in edges.items():
        for b in bs:
            indeg[b] += 1
    order = []
    while pending:
        for m in pending:
            if indeg[m] == 0:
                break
        else:
            raise SystemExit('order.conf: the rules form a cycle among ' + ' '.join(pending))
        pending.remove(m)
        order.append(m)
        for b in edges.get(m, ()):
            indeg[b] -= 1
    pos = {m: i for i, m in enumerate(order)}

    # conflicts, and how each is decided
    ours = {}
    for m, paths in shipped.items():
        als = set()
        for p in paths:
            als.update(kmod.modinfo(p).get('alias', []))
        if als:
            ours[m] = sorted(als)
    other = {}
    alias_path = os.path.join(o.toolkit, 'modules.alias')
    if os.path.exists(alias_path):
        other['toolkit'] = alias_file(alias_path)
    built_path = {}
    if o.linux:
        # the official modules as this build made them (the 5.10 toolkits
        # carry no modules.alias)
        built = {}
        for d, _, files in os.walk(o.linux):
            for f in files:
                m = f[:-3]
                if f.endswith('.ko') and m in off_set and m not in shipped and m not in built:
                    built[m] = kmod.modinfo(os.path.join(d, f)).get('alias', [])
                    built_path[m] = os.path.join(d, f)
        other['kernel'] = built

    # a loser's own softdep (MODULE_SOFTDEP, r8169's "pre: realtek") stays:
    # kmod takes only the first softdep line for a module, and the one in
    # the snippet comes before the module's own (modules.softdep), so the
    # snippet line carries the module's own pre (first) and post as well
    softpost = {}
    for b, winners in softdeps.items():
        path = shipped[b][0] if b in shipped else built_path.get(b)
        if not path:
            continue
        pre, post, cur = [], [], None
        for entry in kmod.modinfo(path).get('softdep', []):
            for tok in entry.split():
                if tok in ('pre:', 'post:'):
                    cur = pre if tok == 'pre:' else post
                elif cur is not None and tok not in cur:
                    cur.append(tok)
        softdeps[b] = pre + [a for a in winners if a not in pre]
        if post:
            softpost[b] = post
    for d in o.dsm or []:
        other['dsm ' + os.path.basename(os.path.normpath(d))] = alias_file(os.path.join(d, 'modules.alias'))
    pairs = {}
    for (a, b), s in conflicts(ours, ours).items():
        pairs.setdefault(tuple(sorted((a, b))), ('package', s))
    ours_norm = {norm(m) for m in ours}
    for src, mods in other.items():
        mods = {by_norm.get(norm(m), m): v for m, v in mods.items() if norm(m) not in ours_norm}
        for (a, b), s in conflicts(ours, mods).items():
            pairs.setdefault(tuple(sorted((a, b))), (src, s))
    decided, undecided = [], []
    for (a, b), (src, s) in sorted(pairs.items()):
        ra = a in edges and b in edges[a]
        rb = b in edges and a in edges[b]
        if ra or rb:
            how = 'rule'
        elif a in off_set and b in off_set:
            how = 'kernel order'
        else:
            undecided.append((a, b, src, s))
            continue
        first, second = (a, b) if pos.get(a, 1e9) < pos.get(b, 1e9) else (b, a)
        decided.append((first, second, how, src, s))
    return dict(order=order, shipped=shipped, official=off_set, softdeps=softdeps,
                softpost=softpost, rules=rules, used=used, placeholders=placeholders,
                decided=decided, undecided=undecided)


def softdep_line(b, pre, post):
    return f'softdep {b} pre: ' + ' '.join(pre) + (' post: ' + ' '.join(post) if post else '')


def snippet_text(softdeps, softpost):
    if not softdeps:
        return ''
    lines = ['# Written by arc-modules scripts/order.py from config/order.conf.',
             '# The specific drivers load before the fallback that also claims',
             '# their devices, so it only gets what is left. A module\'s own',
             '# softdep is part of its line: kmod reads only the first.']
    for b in sorted(softdeps):
        lines.append(softdep_line(b, softdeps[b], softpost.get(b)))
    return '\n'.join(lines) + '\n'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--toolkit', required=True)
    ap.add_argument('--rules', required=True)
    ap.add_argument('--dsm', action='append')
    ap.add_argument('--linux')
    ap.add_argument('--check', action='store_true')
    o = ap.parse_args()
    r = compute(o)
    text = ''.join(m + '.ko\n' for m in r['order'])
    snip = snippet_text(r['softdeps'], r['softpost'])
    rc = 0
    print()
    print('## modules.order')
    print(f'{len(r["order"])} lines: {len(r["official"])} official, '
          f'{len([m for m in r["shipped"] if m not in r["official"]])} added, '
          f'placeholders for DSM\'s own: {" ".join(r["placeholders"]) or "-"}')
    print('rules applied (order.conf lines): ' + (' '.join(map(str, r['used'])) or '-'))
    for b in sorted(r['softdeps']):
        print(softdep_line(b, r['softdeps'][b], r['softpost'].get(b)))
    print(f'## alias conflicts decided ({len(r["decided"])})')
    for first, second, how, src, s in r['decided']:
        print(f'{first} before {second}  [{how}; {src}]  {s[0]} / {s[1]}')
    if r['undecided']:
        print(f'## alias conflicts without a rule ({len(r["undecided"])}): add them to order.conf')
        for a, b, src, s in r['undecided']:
            print(f'{a} / {b}  [{src}]  {s[0]} / {s[1]}')
        rc = 1
    if o.check:
        mo = os.path.join(o.out, 'modules.order')
        have = open(mo).read() if os.path.exists(mo) else None
        sp = os.path.join(o.out, SNIPPET)
        hsnip = open(sp).read() if os.path.exists(sp) else ''
        lines = (have or '').splitlines()
        dup = sorted({x for x in lines if lines.count(x) > 1})
        miss = sorted(m + '.ko' for m in r['shipped'] if m + '.ko' not in lines)
        print(f'## check: modules.order {"matches" if have == text else "DIFFERS"}, '
              f'snippet {"matches" if hsnip == snip else "DIFFERS"}, '
              f'duplicates {" ".join(dup) or "-"}, shipped but not listed {" ".join(miss) or "-"}')
        if have != text or hsnip != snip or dup or miss:
            rc = 1
        return rc
    if rc:
        return rc
    with open(os.path.join(o.out, 'modules.order'), 'w') as f:
        f.write(text)
    sp = os.path.join(o.out, SNIPPET)
    if snip:
        os.makedirs(os.path.dirname(sp), exist_ok=True)
        with open(sp, 'w') as f:
            f.write(snip)
    elif os.path.exists(sp):
        os.remove(sp)
        if not os.listdir(os.path.dirname(sp)):
            os.rmdir(os.path.dirname(sp))
    return 0


if __name__ == '__main__':
    sys.exit(main())
