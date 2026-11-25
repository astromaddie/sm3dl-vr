"""vr_motion_replay.py RUN_DIR: Mario's shown position per 90 Hz eye frame, blend off against on.

Reads RUN_DIR/motion.csv (SM3DL_VR_MOTION_LOG, 0290037 and later: a row per new frame and per eye
frame). Unattended runs have the headset in standby, so the eyes run at about 10 Hz. This replays
the eye loop at 90 Hz over the logged frames with the same rule as vr_live_begin (shown time, margin,
match, blend), and checks that rule against the eye frames the headset really drew."""
import csv, sys, math, statistics
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt

run = sys.argv[1]
rows = [r for r in csv.DictReader(open(run + '/motion.csv')) if None not in r.values() and r.get('match', '') != '']
for r in rows:
    for k in ('now_ns', 'stamp_ns', 'smooth_ns', 'at_ns'):
        r[k] = float(r[k])
    for k in ('pub', 'prev_pub', 'newest_pub', 'count', 'match'):
        r[k] = int(r[k])
    for k in ('blend', 'x', 'y', 'z', 'bx', 'by', 'bz', 'ax', 'ay', 'az', 'tx', 'ty', 'tz', 'margin_ms'):
        r[k] = float(r[k])
F = {}
for r in rows:
    if r['kind'] == 'frame':
        F[r['pub']] = r
Fl = [F[p] for p in sorted(F)]
E = [r for r in rows if r['kind'] == 'eye']
print('frame rows %d (pubs %d..%d, %d missing), eye rows %d' % (len(Fl), Fl[0]['pub'], Fl[-1]['pub'],
      Fl[-1]['pub'] - Fl[0]['pub'] + 1 - len(Fl), len(E)))

gaps = [b['stamp_ns'] - a['stamp_ns'] for a, b in zip(Fl, Fl[1:]) if b['pub'] == a['pub'] + 1]
period = statistics.median(gaps)
print('game frames: median gap %.2f ms (%.1f a second), p10 %.2f p90 %.2f' % (
    period / 1e6, 1e9 / period, sorted(gaps)[len(gaps) // 10] / 1e6, sorted(gaps)[len(gaps) * 9 // 10] / 1e6))
moves = [math.dist((a['bx'], a['by'], a['bz']), (b['bx'], b['by'], b['bz'])) for a, b in zip(Fl, Fl[1:]) if b['pub'] == a['pub'] + 1]
print('frames where Mario moved: %d of %d; consecutive identical frames while moving: %d' % (
    sum(1 for m in moves if m > 0.5), len(moves),
    sum(1 for i in range(1, len(moves) - 1) if moves[i] < 1e-3 and moves[i - 1] > 2 and moves[i + 1] > 2)))

# blend on from the first eye row that blended, off again at the last
on_rows = [e for e in E if e['prev_pub'] > 0]
on_from, on_to = on_rows[0]['now_ns'], on_rows[-1]['now_ns']
print('blend on in the log from %.1f s to %.1f s' % ((on_from - Fl[0]['now_ns']) / 1e9, (on_to - Fl[0]['now_ns']) / 1e9))

HAVE_A = any(abs(r['ax']) > 0 for r in Fl)


def avail(t):
    """the frames published by t (the eye thread takes them at its next frame)"""
    lo, hi = 0, len(Fl)
    while lo < hi:
        m = (lo + hi) // 2
        if Fl[m]['stamp_ns'] <= t:
            lo = m + 1
        else:
            hi = m
    return lo  # Fl[:lo]


def pos(r):
    return (r['bx'], r['by'], r['bz'])


class Loop:
    """vr_live_begin's choice at 90 Hz"""

    def __init__(self):
        self.peak, self.last = 5e6, None

    def shown(self, t, blend):
        n = avail(t)
        if n < 2:
            return None
        h = Fl[max(0, n - 3):n]
        newest = h[-1]
        if not blend:
            return pos(newest), t - newest['stamp_ns'], 0, 1.0, 0, newest['ident']
        due = t - newest['smooth_ns'] - period
        dt = t - self.last if self.last else 0
        self.last = t
        self.peak = max(0.0, self.peak - 1e-3 * min(max(dt, 0), 1e9))
        if due < 0.75 * period:
            self.peak = max(self.peak, due)
        margin = min(max(self.peak + 1e6, 2e6), 12e6)
        at = t - period - margin
        b = len(h) - 1
        while b > 1 and h[b - 1]['smooth_ns'] >= at:
            b -= 1
        A, B = h[b - 1], h[b]
        tt = (at - A['smooth_ns']) / (B['smooth_ns'] - A['smooth_ns']) if B['smooth_ns'] > A['smooth_ns'] else 1
        late = tt > 1
        tt = min(1, max(0, tt))
        age = t - (A['stamp_ns'] + tt * (B['stamp_ns'] - A['stamp_ns']))
        if A['pub'] + 1 != B['pub'] or B['match'] < 0 or tt >= 1:
            return pos(B), age, late, 1.0, margin, B['ident']
        # B's followed draw and the draw the blend matched it to in A (logged with B since 0635eec)
        pa, pb = (B['ax'], B['ay'], B['az']) if HAVE_A else pos(A), pos(B)
        return tuple(pb[k] + (pa[k] - pb[k]) * (1 - tt) for k in range(3)), age, late, tt, margin, B['ident']


def replay(t0, t1, blend):
    loop, out, t = Loop(), [], t0
    while t < t1:
        s = loop.shown(t, blend)
        if s:
            out.append((t,) + s)
        t += 1e9 / 90
    return out


# the logged segments: off before on_from, on after
off = replay(Fl[0]['stamp_ns'] + 1e9, on_from - 1e9, False)
on = replay(on_from + 1e9, on_to, True)


def motion_stats(seq, name):
    # a step between two different followed draws (the log's pick moves between Mario's parts) isn't motion
    steps = [math.dist(a[1], b[1]) for a, b in zip(seq, seq[1:])]
    inside = [i for i in range(3, len(steps) - 3) if max(steps[i - 3:i + 4]) > 3 and max(steps[i - 3:i + 4]) < 300
              and len(set(seq[j][6] for j in range(i - 2, i + 3))) == 1]
    still = sum(1 for i in inside if steps[i] < 1e-3)
    # unevenness: how much each step differs from the mean of its neighbours (units)
    dev = [abs(steps[i] - (steps[i - 1] + steps[i + 1]) / 2) for i in inside]
    ages = [s[2] / 1e6 for s in seq]
    late = sum(1 for s in seq if s[3])
    print('%s: %d eye frames in motion, %d of them repeat the last (%.1f%%); mean |step - neighbours| %.2f units; '
          'shown age mean %.1f ms (p90 %.1f); late %d of %d (%.2f%%)' % (
              name, len(inside), still, 100.0 * still / max(1, len(inside)), statistics.mean(dev) if dev else 0,
              statistics.mean(ages), sorted(ages)[len(ages) * 9 // 10], late, len(seq), 100.0 * late / max(1, len(seq))))
    return statistics.mean(ages)


age_off = motion_stats(off, 'off')
age_on = motion_stats(on, 'on ')
print('latency added by the blend: %.1f ms on average (shown scene age %.1f against %.1f ms)' % (age_on - age_off, age_on, age_off))
print('margin: mean %.1f ms' % statistics.mean(s[5] / 1e6 for s in on))

# check against the eye frames the headset drew: their logged shown position against the rule at their own shown time
errs = []
for e in E:
    if e['prev_pub'] <= 0 or e['count'] <= 0:
        continue
    A, B = F.get(e['prev_pub']), F.get(e['pub'])
    if not A or not B:
        continue
    tt = (e['at_ns'] - A['smooth_ns']) / (B['smooth_ns'] - A['smooth_ns'])
    tt = min(1, max(0, tt))
    want = tuple(B[k] + (A[k] - B[k]) * (1 - tt) for k in ('bx', 'by', 'bz'))
    errs.append(math.dist(want, (e['x'], e['y'], e['z'])))
if errs:
    print('logged eye frames that blended: %d; their shown position against the rule: max %.3f units, mean %.3f' % (
        len(errs), max(errs), statistics.mean(errs)))

# snaps: frame pairs where Mario's draw moved more than 400 units
for a, b in zip(Fl, Fl[1:]):
    if b['pub'] == a['pub'] + 1 and a['count'] and b['count']:
        d = math.dist(pos(a), pos(b))
        if d > 400:
            near = [e for e in E if e['pub'] == b['pub']]
            print('snap: frames %d -> %d, Mario moved %.0f units (%s); matched %d; eye frames showing %d: %s' % (
                a['pub'], b['pub'], d, ' '.join('%.0f' % v for v in pos(b)), b['match'], b['pub'],
                ', '.join('blend %.2f at %.0f %.0f %.0f' % (e['blend'], e['x'], e['y'], e['z']) for e in near) or 'none'))
smear = [e for e in E if e['prev_pub'] > 0 and e['count'] > 0 and math.dist((e['x'], e['y'], e['z']), (e['ax'], e['ay'], e['az'])) > 400]
print('eye frames blending Mario across more than 400 units:', len(smear))


def first_jump(seq):
    base = statistics.median(p[1][1] for p in seq[:90])
    for s in seq:
        if s[1][1] > base + 40:
            return s[0]
    return seq[0][0]


colours = {'off': '#eb6834', 'on': '#2a78d6'}
fig, axes = plt.subplots(2, 1, figsize=(11, 7), sharex=True)
for ax, (name, seq) in zip(axes, (('off', off), ('on', on))):
    j0 = first_jump(seq) - 0.5e9
    pts = [s for s in seq if j0 <= s[0] <= j0 + 10e9]
    ax.plot([(s[0] - j0) / 1e9 for s in pts], [s[1][1] for s in pts], '-o', color=colours[name], lw=1.2, ms=2)
    ax.set_ylabel('Mario height (game units)')
    ax.set_title('Blend ' + name.title() + ': Every 90 Hz Eye Frame', loc='left', fontsize=11)
    ax.grid(alpha=0.2)
axes[1].set_xlabel('seconds from the first jump')
fig.tight_layout()
fig.savefig(run + '/motion-height.png', dpi=110)

fig, ax = plt.subplots(figsize=(11, 4.2))
for name, seq in (('off', off), ('on', on)):
    j0 = first_jump(seq) - 0.05e9
    pts = [s for s in seq if j0 <= s[0] <= j0 + 0.45e9]
    ax.plot([(s[0] - j0) / 1e6 for s in pts], [s[1][1] - pts[0][1][1] for s in pts], '-o', color=colours[name], lw=1.5, ms=5,
            label='Blend ' + name.title())
ax.set_xlabel('ms'); ax.set_ylabel('height from the take-off (units)'); ax.grid(alpha=0.2)
ax.legend(frameon=False); ax.set_title('The Rise of One Jump, Every 90 Hz Eye Frame', loc='left', fontsize=11)
fig.tight_layout(); fig.savefig(run + '/motion-jump-zoom.png', dpi=110)
