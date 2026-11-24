"""Analyse a VR capture (SM3DL_VR_CAPTURE) and drive its offscreen replay.

  vr_analyze.py jobs <dir>    classify draws, fit the uniform layout, write jobs.txt
  vr_analyze.py views <dir>   jobs for fixed eye poses around the real game camera (game camera
                              and capture camera captures alike), write jobs.txt and views.json
  vr_analyze.py report <dir>  diff the replays against the game's images, write report.txt

Needs numpy and Pillow.
"""

import json
import math
import sys
from collections import Counter
from pathlib import Path

import numpy as np
from PIL import Image

VERTEX_FLOATS = 24  # GpuVertex: pos, color, tc01, tc2w, quat, view


def load(d):
    surfaces, cameras, events, draws = {}, {}, [], []
    for line in (d / "capture.jsonl").read_text().splitlines():
        r = json.loads(line)
        t = r.pop("type")
        if t == "surface":
            surfaces[r["id"]] = r
        elif t == "camera":
            cameras[r["pass"]] = r
        elif t == "event":
            events.append(r)
        else:
            draws.append(r)
    blob = np.fromfile(d / "capture.bin", dtype=np.float32)
    for r in draws:
        a, n = r["raw_at"] // 4, r["raw_n"]
        r["raw"] = blob[a:a + n * VERTEX_FLOATS].reshape(n, VERTEX_FLOATS)[:, :4].astype(np.float64)
        a, n = r["fin_at"] // 4, r["fin_n"]
        r["fin"] = blob[a:a + n * VERTEX_FLOATS].reshape(n, VERTEX_FLOATS)[:, :4].astype(np.float64)
        f = np.array(r["f"], dtype=np.float64).reshape(96, 4)
        r["c"] = f  # vs.f holds x,y,z,w
        r["in"] = np.array(r["in0"], dtype=np.float64).reshape(16, 4)
    return surfaces, cameras, events, draws


def find_p(r):
    """Uniform rows k..k+3 whose inverse maps every clip vertex of the draw to w = 1 (a projection).
    The title keeps P in c0..c3, courses in c86..c89."""
    if "p_row" in r:
        return r["p_row"]
    r["p_row"] = None
    pos = r["raw"] if len(r["raw"]) else r["fin"]
    if not len(pos):
        return None
    for k in [86, 0] + [k for k in range(93) if k not in (0, 86)]:
        m = r["c"][k:k + 4]
        if abs(np.linalg.det(m)) < 1e-12:
            continue
        e = pos @ np.linalg.inv(m).T
        if np.max(np.abs(e[:, 3] - 1)) < 1e-3:
            r["p_row"] = k
            break
    return r["p_row"]


def proj(r):
    k = find_p(r)
    return r["c"][k:k + 4] if k is not None else np.eye(4)


def mv(r, row=32):
    m = np.eye(4)
    m[:3] = r["c"][row:row + 3]
    return m


def fit_layout(r):
    """Which uniform rows reproduce the first vertex: P = c0..c3 times a 3x4 MV, or a full 4x4."""
    if not r["has_in"]:
        return None
    out = np.array(r["out0"])
    c = r["c"]
    k = find_p(r)
    if k is None:
        return (float("inf"), "no P", -1, -1)
    best = None
    for reg in range(16):
        p = np.append(r["in"][reg][:3], 1.0)
        if not np.all(np.isfinite(p)):
            continue
        for row in [32] + [j for j in range(94) if j != 32 and abs(j - k) > 3]:
            clip = c[k:k + 4] @ (np.vstack([c[row:row + 3], [0, 0, 0, 1]]) @ p)
            err = np.max(np.abs(clip - out)) / max(1.0, np.max(np.abs(out)))
            if best is None or err < best[0]:
                best = (err, "P*MV", reg, row)
            if err < 1e-4:
                return best
        for row in range(93):
            clip = c[row:row + 4] @ p
            err = np.max(np.abs(clip - out)) / max(1.0, np.max(np.abs(out)))
            if err < best[0]:
                best = (err, "MVP", reg, row)
            if err < 1e-4:
                return best
    return best


def classify(r, surfaces):
    s = surfaces[r["color"]]
    if s["h"] == 320:
        return "bottom"
    if s["h"] != 400:
        return "rtt"
    pos = r["raw"] if len(r["raw"]) else r["fin"]
    if len(pos) and np.all(np.abs(pos[:, 3] - 1.0) < 1e-4):
        return "2d"
    if r["stencil"] and r["color_mask"] == 0:
        return "stencil_volume"
    if r["stencil"]:
        return "stencil_shade"
    if find_p(r) is None:
        if len(pos) and np.ptp(pos[:, 3]) < 1e-3 * abs(pos[0, 3]) and not r["depth_test"]:
            return "hud3d"  # flat HUD quads at one stereo depth, no depth test
        return "no_p"  # no uniform rows act as its projection
    if not r["lighting"] and not r["fog"] and len(pos):
        e = pos @ np.linalg.inv(proj(r)).T
        if np.median(np.linalg.norm(e[:, :3], axis=1)) > 30000:
            return "sky"  # unlit, unfogged and far: the backdrop dome
    return "world"


def eye_of(r, pos):
    pinv = np.linalg.inv(proj(r))
    e = pos @ pinv.T
    return e


def look_at_view(cam):
    """The camera's 3x4 view, in whichever layout maps its own position to the eye origin."""
    v = np.array(cam["view"], dtype=np.float64)
    pos = np.array(cam["pos_at_up"][0:3])
    best = None
    for name, m in (("rows", v.reshape(3, 4)), ("cols", v.reshape(4, 3).T)):
        err = np.linalg.norm(m @ np.append(pos, 1))
        if best is None or err < best[0]:
            best = (err, name, np.vstack([m, [0, 0, 0, 1]]))
    return best


def rot_y_about(anchor, up, deg):
    up = up / np.linalg.norm(up)
    t = math.radians(deg)
    k = np.array([[0, -up[2], up[1]], [up[2], 0, -up[0]], [-up[1], up[0], 0]])
    rot = np.eye(3) + math.sin(t) * k + (1 - math.cos(t)) * (k @ k)
    m = np.eye(4)
    m[:3, :3] = rot
    m[:3, 3] = anchor - rot @ anchor
    return m


def refit(r):
    m = np.eye(4)
    if r["refit"]:
        ax, bx, ay, by = r["refit_m"]
        m[0] = [ax, 0, 0, bx]
        m[1] = [0, ay, 0, by]
    return m


def analyse(d):
    surfaces, cameras, events, draws = load(d)
    top_events = [e for e in events if e["kind"] == 2 and e["top"]]
    right_events = [e for e in events if e["kind"] == 2 and e["right"]]
    left_end = top_events[0]["i"]
    left_pass = max(draws[e["draw"]]["pass"] for e in events[:left_end] if e["kind"] == 0)
    right_end = next((e["i"] for e in right_events if e["i"] > left_end), None)
    for r in draws:
        r["cls"] = classify(r, surfaces)
    return surfaces, cameras, events, draws, left_end, left_pass, right_end


def matrix_line(mid, m):
    return f"mat {mid} " + " ".join(f"{x:.9g}" for x in m.reshape(-1))


def jobs(d):
    surfaces, cameras, events, draws, left_end, left_pass, right_end = analyse(d)
    target = events[left_end]["surface"]
    left = [r for r in draws if r["pass"] == left_pass]
    world = [r for r in left if r["cls"] in ("world", "stencil_volume", "stencil_shade", "sky")]
    lines = []
    summary = {"left_pass": left_pass, "left_end": left_end, "right_end": right_end, "target": target}

    # main projection: the most common P among world draws
    keys = Counter(tuple(np.round(proj(r), 5).reshape(-1)) for r in world)
    main_p = np.array(keys.most_common(1)[0][0]).reshape(4, 4)
    summary["p_groups"] = [[n, list(k)] for k, n in keys.most_common()]

    # sky: world draws whose P differs from the main one, or that write no depth and sit far away
    for r in world:
        same_p = np.allclose(proj(r), main_p, atol=1e-4)
        r["main_p"] = same_p
        if r["cls"] == "world" and len(r["raw"]):
            e = eye_of(r, r["raw"])
            r["eye_dist"] = float(np.median(np.linalg.norm(e[:, :3] / e[:, 3:4], axis=1)))
        else:
            r["eye_dist"] = 0.0
    if world:
        dists = sorted(r["eye_dist"] for r in world if r["cls"] == "world")
        median = dists[len(dists) // 2] if dists else 0
        summary["median_eye_dist"] = median

    # camera for the orbit: the central LookAt camera of the left pass
    cam = cameras.get(left_pass) or cameras.get(0)
    if cam and cam["ok"]:
        err, layout, view = look_at_view(cam)
        pos = np.array(cam["pos_at_up"][0:3])
        at = np.array(cam["pos_at_up"][3:6])
        up = np.array(cam["pos_at_up"][6:9])
    else:
        # no camera read: orbit in the capture camera's own eye space, about the point straight
        # ahead at the median depth of the world draws
        err, layout, view = 0.0, "eye space (camera not read)", np.eye(4)
        pos = np.zeros(3)
        at = np.array([0.0, 0.0, -summary.get("median_eye_dist", 100.0)])
        up = np.array([0.0, 1.0, 0.0])
    summary["camera_layout"] = layout
    summary["camera_pos_err"] = float(err)
    world_up = np.array([0.0, 1.0, 0.0])
    summary["camera"] = {"pos": pos.tolist(), "at": at.tolist(), "up": up.tolist(), "distance": float(np.linalg.norm(at - pos))}
    # check: the target projects near the screen centre
    c_at = main_p @ (view @ np.append(at, 1))
    summary["at_ndc"] = (c_at[:3] / c_at[3]).tolist()

    vinv = np.linalg.inv(view)
    pinv = np.linalg.inv(main_p)
    dist = float(np.linalg.norm(at - pos))

    def eye_matrix(world_move, sky=False):
        # world_move moves the camera; the eye sees the world moved by its inverse
        x = view @ np.linalg.inv(world_move) @ vinv
        if sky:
            x = x.copy()
            x[:3, 3] = 0
        return main_p @ x @ pinv

    side = np.cross(at - pos, world_up)
    side /= np.linalg.norm(side)
    translate = np.eye(4)
    translate[:3, 3] = 0.08 * dist * side + 0.04 * dist * world_up
    orbits = {
        "yaw0": rot_y_about(at, world_up, 0),
        "yaw90": rot_y_about(at, world_up, 90),
        "yaw180": rot_y_about(at, world_up, 180),
        "translated": translate,
    }

    def job(name, until, winding, assign):
        lines.append(f"job {name}")
        lines.append(f"target {target}")
        lines.append(f"until {until}")
        lines.append(f"winding {winding}")
        mats = {}
        for r in draws:
            if r["i"] not in assign:
                continue
            mode, m = assign[r["i"]]
            if m is None:
                lines.append(f"draw {r['i']} {mode} -1")
                continue
            key = m.tobytes()
            if key not in mats:
                mats[key] = len(mats)
                lines.append(matrix_line(mats[key], m))
            lines.append(f"draw {r['i']} {mode} {mats[key]}")
        lines.append("end")

    job("identity_final", left_end, 0, {r["i"]: ("r", refit(r)) for r in left if r.get("cached")})
    for w in (0, 1):
        job(f"identity_raw_w{w}", left_end, w,
            {r["i"]: ("r", refit(r)) for r in left if r["cls"] not in ("rtt", "bottom")})
        for name, move in orbits.items():
            assign = {}
            for r in left:
                if r["cls"] in ("2d", "hud3d"):
                    assign[r["i"]] = ("x", None)
                elif r["cls"] == "sky":
                    assign[r["i"]] = ("r", refit(r) @ eye_matrix(move, sky=True) if r["main_p"] else refit(r))
                elif r["cls"] in ("world", "stencil_volume", "stencil_shade"):
                    pd = proj(r)
                    e = pd @ view @ np.linalg.inv(move) @ vinv @ np.linalg.inv(pd)
                    assign[r["i"]] = ("r", refit(r) @ e)
            job(f"{name}_w{w}", left_end, w, assign)
            if name != "yaw0":
                bare = dict(assign)
                for r in left:
                    if r["cls"] == "sky":
                        bare[r["i"]] = ("x", None)
                job(f"{name}_nosky_w{w}", left_end, w, bare)

    # the game's right eye: pair left and right draws in order and take the right camera from them
    right_pass = left_pass + 1
    right = [r for r in draws if r["pass"] == right_pass]
    summary["right_draws"] = len(right)
    if right and right_end is not None:
        pairs = list(zip(left, right))
        xs = []
        for a, b in pairs:
            if a["cls"] == "world" and a["raw_n"] == b["raw_n"] and a["vs_entry"] == b["vs_entry"]:
                fa, fb = fit_layout(a), fit_layout(b)
                if fa and fb and fa[1] == "P*MV" and fb[1] == "P*MV" and fa[0] < 1e-4 and fb[0] < 1e-4:
                    xs.append((a, b, mv(b, fb[3]) @ np.linalg.inv(mv(a, fa[3]))))
        summary["right_pairs"] = len(xs)
        if xs:
            stack = np.array([x for _, _, x in xs])
            ref_x = np.median(stack, axis=0)
            summary["right_x_spread"] = float(np.max(np.abs(stack - ref_x)))
            summary["right_x"] = ref_x.tolist()
            p_r = Counter(tuple(np.round(proj(b), 5).reshape(-1)) for _, b, _ in xs).most_common(1)[0][0]
            p_r = np.array(p_r).reshape(4, 4)
            summary["p_right"] = p_r.tolist()
            for w in (0, 1):
                assign = {}
                for i, r in enumerate(left):
                    if r["cls"] in ("world", "stencil_volume", "stencil_shade", "sky"):
                        pr = proj(right[i]) if i < len(right) and right[i]["cls"] == r["cls"] else p_r
                        assign[r["i"]] = ("r", refit(r) @ pr @ ref_x @ np.linalg.inv(proj(r)))
                    elif r["cls"] == "2d":
                        assign[r["i"]] = ("r", refit(r))
                job(f"right_eye_w{w}", left_end, w, assign)

    # uniform layout across the left pass's 3D draws
    fits = Counter()
    exceptions = []
    for r in left:
        if r["cls"] in ("2d", "rtt", "bottom"):
            continue
        f = fit_layout(r)
        if f is None:
            fits["no input"] += 1
            continue
        ok = f[0] < 1e-4
        label = f"{f[1]} rows {f[3]}" if ok else "no fit"
        fits[(r["cls"], label, bool(r.get("main_p", True)))] += 1
        if not ok or f[1] != "P*MV" or f[3] != 32:
            exceptions.append({"draw": r["i"], "cls": r["cls"], "fit": [float(f[0]), f[1], f[2], f[3]],
                               "vs_entry": r["vs_entry"], "n": r["raw_n"]})
    summary["fits"] = [[str(k), n] for k, n in fits.most_common()]
    summary["exceptions"] = exceptions[:40]
    summary["exception_count"] = len(exceptions)
    summary["classes_left"] = Counter(r["cls"] for r in left).most_common()
    summary["classes_all"] = Counter((r["pass"], r["cls"]) for r in draws).most_common()
    summary["draws"] = len(draws)
    summary["events"] = Counter(e["kind"] for e in events).most_common()

    # how far the drawn world reaches outside the original view (culling input for milestone 2)
    pts = []
    for r in left:
        if r["cls"] == "world" and r.get("main_p") and len(r["raw"]):
            pts.append(r["raw"])
    if pts:
        clip = np.vstack(pts)
        front = clip[:, 3] > 0
        ndc = clip[front, :3] / clip[front, 3:4]
        outside = np.mean((np.abs(ndc[:, 0]) > 1) | (np.abs(ndc[:, 1]) > 1))
        e = clip[front] @ pinv.T
        wpos = (e / e[:, 3:4]) @ vinv.T
        rel = wpos[:, :3] - at
        summary["world_vertices"] = int(front.sum())
        summary["share_outside_view"] = float(outside)
        summary["world_extent_from_anchor"] = {
            "min": rel.min(axis=0).tolist(), "max": rel.max(axis=0).tolist(),
            "p5": np.percentile(rel, 5, axis=0).tolist(), "p95": np.percentile(rel, 95, axis=0).tolist()}
        summary["ndc_x_range"] = [float(ndc[:, 0].min()), float(ndc[:, 0].max())]
        summary["ndc_y_range"] = [float(ndc[:, 1].min()), float(ndc[:, 1].max())]

    (d / "jobs.tmp").write_text("\n".join(lines) + "\n")
    (d / "jobs.tmp").replace(d / "jobs.txt")
    (d / "summary.json").write_text(json.dumps(summary, indent=1))
    print(json.dumps({k: v for k, v in summary.items() if k not in ("exceptions", "p_groups", "classes_all")}, indent=1))


def look_at(pos, at, up):
    """A LookAt view in the game's layout (rows, camera looking down -z), checked against captures."""
    z = pos - at
    z = z / np.linalg.norm(z)
    x = np.cross(up, z)
    x = x / np.linalg.norm(x)
    y = np.cross(z, x)
    m = np.eye(4)
    m[0, :3], m[1, :3], m[2, :3] = x, y, z
    m[:3, 3] = -m[:3, :3] @ pos
    return m


def eye_poses(pos, at):
    """Eye poses around the game camera's target, all from the game camera's own pose."""
    world_up = np.array([0.0, 1.0, 0.0])
    back = pos - at
    dist = np.linalg.norm(back)
    flat = back - world_up * (back @ world_up)
    flat /= np.linalg.norm(flat)
    side = np.cross(world_up, flat)

    def orbit(yaw, elevation, scale=1.0):
        t = math.radians(yaw)
        h = flat * math.cos(t) + side * math.sin(t)
        e = math.radians(elevation)
        return at + scale * dist * (h * math.cos(e) + world_up * math.sin(e))

    elev = math.degrees(math.asin(np.clip((back @ world_up) / dist, -1, 1)))
    shift = 0.08 * dist * side + 0.04 * dist * world_up
    return {
        "yaw0": (pos, at),
        "yaw90": (orbit(90, elev), at),
        "yaw180": (orbit(180, elev), at),
        "above45": (orbit(0, 45), at),
        "shift": (pos + shift, at + shift),
        "table": (orbit(30, 45, 3.0), at),
        "top": (orbit(0, 89, 14.0), at),
    }, elev


def views(d):
    """Replay jobs for fixed eye poses around the real game camera, the same for a game camera
    capture and a capture camera one, so the two can be compared view for view."""
    surfaces, cameras, events, draws, left_end, left_pass, right_end = analyse(d)
    target = events[left_end]["surface"]
    left = [r for r in draws if r["pass"] == left_pass]
    world = [r for r in left if r["cls"] in ("world", "stencil_volume", "stencil_shade", "sky")]
    keys = Counter(tuple(np.round(proj(r), 5).reshape(-1)) for r in world)
    p_cap = np.array(keys.most_common(1)[0][0]).reshape(4, 4)
    cam = cameras.get(left_pass) or cameras.get(0)
    # The runtime draws a frame after the patch has put the real camera back, so the record's
    # pos_at_up/view is the real camera. With the capture camera on, the draws used it: take its
    # pose from the record's cap (the hook's last swap) and the game's own pose from real.
    wide = bool(cam.get("wide"))  # the capture camera was on when the capture started
    pau = np.array(cam["real"] if wide else cam["pos_at_up"], dtype=np.float64)
    pos, at, up = pau[0:3], pau[3:6], pau[6:9]
    cap = np.array(cam["cap"] if wide else cam["pos_at_up"], dtype=np.float64)
    v_cap = look_at(cap[0:3], cap[3:6], cap[6:9]) if wide else np.vstack([np.array(cam["view"]).reshape(3, 4), [0, 0, 0, 1]])
    check = np.abs(look_at(cap[0:3], cap[3:6], cap[6:9]) - v_cap).max()
    # the eye uses the game's projection: the capture's own, with the field of view put back
    cot_cap = max(abs(p_cap[0, 1]), abs(p_cap[1, 0]), abs(p_cap[0, 0]), abs(p_cap[1, 1]))
    p_eye = p_cap.copy()
    if wide:
        s = cam["game_cot"] / (1 / math.tan(math.radians(cam["fov"] / 2)))
        p_eye[0] *= s
        p_eye[1] *= s
    poses, elev = eye_poses(pos, at)
    summary = {"wide": wide, "fov": cam.get("fov", 0), "lookat_check": float(check),
               "real_camera": pau.tolist(), "capture_camera": cap.tolist(), "elevation": elev,
               "p_cap_cot": float(cot_cap), "classes_left": Counter(r["cls"] for r in left).most_common()}
    # what the capture holds: world draws and vertices, and how far they reach from the target
    pts = [r["raw"] for r in left if r["cls"] == "world" and len(r["raw"])]
    if pts:
        clip = np.vstack(pts)
        clip = clip[clip[:, 3] > 0]
        e = clip @ np.linalg.inv(p_cap).T
        wpos = (e / e[:, 3:4]) @ np.linalg.inv(v_cap).T
        rel = wpos[:, :3] - at
        horiz = np.hypot(rel[:, 0], rel[:, 2])
        summary["world_draws"] = len(pts)
        summary["cached_draws"] = sum(1 for r in left if r.get("cached"))
        summary["cached_vertices"] = int(sum(len(r["raw"]) for r in left if r.get("cached")))
        summary["world_vertices"] = int(len(clip))
        summary["horizontal_reach_pct"] = {p: float(np.percentile(horiz, p)) for p in (50, 90, 99, 100)}
    lines = []

    def job(name, assign):
        lines.extend([f"job {name}", f"target {target}", f"until {left_end}", "winding 0"])
        mats = {}
        for i, (mode, m) in assign.items():
            if m is None:
                lines.append(f"draw {i} {mode} -1")
                continue
            k = m.tobytes()
            if k not in mats:
                mats[k] = len(mats)
                lines.append(matrix_line(mats[k], m))
            lines.append(f"draw {i} {mode} {mats[k]}")
        lines.append("end")

    job("identity_final", {r["i"]: ("r", refit(r)) for r in draws if r.get("cached")})  # cached: raw only
    job("identity_raw_w0", {r["i"]: ("r", refit(r)) for r in left if r["cls"] not in ("rtt", "bottom")})
    for name, (epos, eat) in poses.items():
        v_eye = look_at(epos, eat, np.array([0.0, 1.0, 0.0]))
        x = v_eye @ np.linalg.inv(v_cap)
        xs = x.copy()
        xs[:3, 3] = 0
        for sky in (True, False):
            assign = {}
            for r in left:
                if r["cls"] in ("2d", "hud3d"):
                    assign[r["i"]] = ("x", None)
                elif r["cls"] == "sky":
                    assign[r["i"]] = ("r", refit(r) @ p_eye @ xs @ np.linalg.inv(proj(r))) if sky else ("x", None)
                elif r["cls"] in ("world", "stencil_volume", "stencil_shade"):
                    assign[r["i"]] = ("r", refit(r) @ p_eye @ x @ np.linalg.inv(proj(r)))
            job(f"view_{name}" + ("" if sky else "_nosky"), assign)
    (d / "jobs.tmp").write_text("\n".join(lines) + "\n")
    (d / "jobs.tmp").replace(d / "jobs.txt")
    (d / "views.json").write_text(json.dumps(summary, indent=1))
    print(json.dumps(summary, indent=1))


def upright(path):
    # targets are stored rotated (240 x 400); the LCD shows them turned a quarter
    return np.asarray(Image.open(path).convert("RGB").transpose(Image.ROTATE_90)).astype(np.int16)


def diff(a, b):
    dlt = np.abs(a - b)
    return {"max": int(dlt.max()), "mean": float(dlt.mean()), "differing_pixels": int(np.any(dlt > 0, axis=2).sum()),
            "over_8": int(np.any(dlt > 8, axis=2).sum())}, dlt


def report(d):
    surfaces, cameras, events, draws, left_end, left_pass, right_end = analyse(d)
    ref_left = upright(d / f"ref_{events[left_end]['ref']}.png")
    out = {}
    pics = {}

    def save_diff(name, dlt):
        img = np.clip(dlt.max(axis=2) * 8, 0, 255).astype(np.uint8)
        Image.fromarray(img).save(d / f"diff_{name}.png")

    for name in ("identity_final", "identity_raw_w0", "identity_raw_w1"):
        p = d / f"{name}.png"
        if p.exists():
            img = upright(p)
            pics[name] = img
            out[name], dlt = diff(img, ref_left)
            save_diff(name, dlt)
    if right_end is not None:
        ref_right = upright(d / f"ref_{events[right_end]['ref']}.png")
        out["left_vs_right_game"], _ = diff(ref_left, ref_right)
        for w in (0, 1):
            p = d / f"right_eye_w{w}.png"
            if p.exists():
                out[f"right_eye_w{w}"], dlt = diff(upright(p), ref_right)
                save_diff(f"right_eye_w{w}", dlt)
    # coverage of the no-sky orbit views: pixels left at the clear colour
    for p in sorted(d.glob("*_nosky_w*.png")):
        img = upright(p)
        corner = img[0, 0]
        empty = np.all(img == corner, axis=2).mean()
        out[p.stem + "_empty_share"] = float(empty)
    (d / "report.json").write_text(json.dumps(out, indent=1))
    print(json.dumps(out, indent=1))


if __name__ == "__main__":
    cmd, path = sys.argv[1], Path(sys.argv[2])
    {"jobs": jobs, "views": views, "report": report}[cmd](path)
