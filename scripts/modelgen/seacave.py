# -*- coding: utf-8 -*-
"""
洞窟（岩窟水道 → 広間 → 水没した通路 → 地底湖 → 出口の水路）の地形モデルを手続き的に作る（Blender 不要）。
見た目の手本は北海道福島町・岩部海岸の海食洞「ツヅラ沢の穴澗（青の洞窟）」（参考写真は Reference/chaso_ref_*）。

  python scripts/modelgen/seacave.py            # 全部（10 分ほど）
  python scripts/modelgen/seacave.py cave_03    # 名前を並べるとそれだけ

出力先: project/Resources/model/seacave/
  cave_NN.glb / cave_NN_albedo.jpg / cave_NN_normal.jpg / cave_NN_rough.png … 洞窟を z で区切った 1 区画（約 70m）

穴澗の特徴として、次を形と質感に写している:
  - 小さな口の奥が、天井の低い・横に広い平たいドームになっている（実物は口 高さ約 3.5m × 幅約 7.5m、
    中は奥行き約 80m・幅最大約 45m・高さ約 11m）。両側は壁を立てずに天井がそのまま水面へ下りる
  - 岩肌は黒〜濃い灰の火山岩で、角ばった岩塊とこぶが一面にある。濡れていて、こぶの頂に白い光の粒が散る
  - 水際と入口の近くには黄土色〜緑の付着物。鍾乳石は無い（石灰岩の洞窟ではないため）
  - 水が下から青く光る（これは水面の glowColor と、apply_seaworld_to_stages.py が置く水際の青い点光源で出す）

generate_stages.py の洞窟は「30m ごとの箱（壁・天井・床）＋円錐の鍾乳石＋箱の岩柱」で、
プリミティブ 1 個ごとに描画コマンドを積んでいた。ここでは
  - 区間ごとの断面（幅・天井の高さ）をなめらかにつないだ 1 本の筒を作り、岩肌の凹凸をノイズで付け、
  - 岩柱（当たり判定の箱の位置はステージ JSON から読む）を同じメッシュに入れ、
  - z で区切った区画ごとに 1 モデル = 1 メッシュ = 1 マテリアルにする（描画は区画ごとに 1 ドロー）。
当たり判定の箱（壁・天井・床・岩柱）はステージ側に残し、壁と天井の箱はこの断面に合わせて
apply_seaworld_to_stages.py が動かす（half_width / ceiling を import して使う）。

座標はワールドそのまま（m）。モデルの Transform は原点・回転なし・スケール 1 で置く。
筒の両端（z = 185 / 790）は崖（cliff_cave）の裏面で塞がれる位置にある。
"""
from __future__ import annotations

import json
import math
import os
import sys
import time

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from seaworld import bake_and_write, grid_tris, rock_column, waterline_points  # noqa: E402
from terrainbake import (BPart, BakedModel, CLASSES, _hash3, fbm3, mix, orient_by, sstep,  # noqa: E402
                         vertex_normals)

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
OUT = os.environ.get("MODELGEN_OUT") or os.path.join(ROOT, "project", "Resources", "model", "seacave")
SCENES = os.path.join(ROOT, "project", "Resources", "Scenes")
META = os.path.join(os.path.dirname(os.path.abspath(__file__)), "seacave_meta.json")

# ---------------------------------------------------------------------------
# 形
# ---------------------------------------------------------------------------
CAVE_Z0, CAVE_Z1 = 185.0, 790.0   # 崖 A の裏面 〜 崖 B の裏面
FLOOR_Y = -22.0                   # generate_stages.py の CAVE_FLOOR_Y
SPRING_Y = -3.0                   # 天井の丸みの起点（水面より少し下。天井が水面へ斜めに下りるように）
DZ = 0.5                          # 輪の間隔（m）
M = 320                           # 輪 1 周の頂点数（＋継ぎ目に 1）
# 区画の境目（z）。区間の境目（330 / 530 / 730）でも切る
CHUNKS = [185.0, 255.0, 330.0, 397.0, 464.0, 530.0, 597.0, 664.0, 730.0, 790.0]
TEX = 2048                        # 区画ごとの albedo（法線・ラフネスは 1/2）
BLEND = 16.0                      # 区間の境目で幅・天井の高さをならす幅（m）
RAIL_CLEAR = 4.0                  # レール（カメラの通り道）から岩肌までの最小距離（m）


def half_width_raw(z):
    """水面の高さでの洞窟の半幅（m）。穴澗の広いドーム（幅最大約 45m）に寄せて、広間・地底湖は横に広い"""
    if z < 330.0:
        return 22.0   # 岩窟水道：口を抜けてすぐの青いドーム
    if z < 390.0:
        return 24.0   # 広間
    if z < 420.0:
        return 20.0   # 水没した通路へ絞っていく
    if z < 590.0:
        return 16.0   # 水没した通路（水の中を進む）
    if z < 620.0:
        return 20.0
    if z < 730.0:
        return 24.0   # 地底湖
    return 18.0       # 出口の水路


def ceiling_raw(z):
    """天井のいちばん高い所の y（m）。穴澗の「高さ約 11m」に寄せて低く平たい"""
    if z < 330.0:
        return 9.5
    if z < 390.0:
        return 11.0
    if z < 420.0:
        return 7.0
    if z < 590.0:
        return 2.5    # 水没した通路：天井は水面のすぐ上
    if z < 620.0:
        return 7.0
    if z < 730.0:
        return 11.0
    return 9.0


def smoothed(fn, z, width=BLEND, n=33):
    zs = z + np.linspace(-width * 0.5, width * 0.5, n)
    return float(np.mean([fn(v) for v in zs]))


def half_width(z):
    return smoothed(half_width_raw, z)


def ceiling(z):
    return smoothed(ceiling_raw, z)


# ---------------------------------------------------------------------------
# レール（ステージ JSON のカメラの waypoint。全ステージ分をつなぐ）
# ---------------------------------------------------------------------------
def load_rail():
    pts = {}
    for s in range(1, 6):
        with open(os.path.join(SCENES, f"Stage{s}.json"), encoding="utf-8") as f:
            ents = json.load(f)["entities"]
        cam = next((e for e in ents if e["name"] == "Camera"), None)
        for c in (cam or {}).get("components", []):
            if c["type"] != "NativeScriptComponent":
                continue
            for sd in c["data"].get("scriptDataList", []):
                if isinstance(sd, dict) and "waypoints" in sd:
                    for w in sd["waypoints"]:
                        pts[round(w["pos"][2], 3)] = w["pos"]
    zs = sorted(pts)
    return np.array([pts[z] for z in zs], float)


def load_pillars():
    """洞窟の岩柱（当たり判定の箱）。どの面にも同じ名前・同じ位置で入っているので全ステージから集める"""
    out = {}
    for s in range(1, 6):
        with open(os.path.join(SCENES, f"Stage{s}.json"), encoding="utf-8") as f:
            ents = json.load(f)["entities"]
        for e in ents:
            n = e["name"]
            if n.split("_")[0] not in ("ChannelRock", "HallRock", "HallPillar", "LakePillar", "LakeRock"):
                continue
            tr = next(c for c in e["components"] if c["type"] == "TransformComponent")["data"]
            out[n] = {"pos": [float(v) for v in tr["position"]], "scale": [abs(float(v)) for v in tr["scale"]]}
    return out


# ---------------------------------------------------------------------------
# 断面
# ---------------------------------------------------------------------------
def profile(W, C, F=FLOOR_Y, ys=SPRING_Y, n_top=2.3, n_bot=5.0, k=2000):
    """断面の輪郭（x, y）と外向き（岩の中へ向かう）の法線。底の中央から反時計回りで 1 周、M+1 点（最後 = 最初）。
    上は起点 ys から天井 C までの低いドーム（n_top が小さいほど丸い）、下は水の中を底へ下りる壁。
    W は水面（y = 0）での半幅になるよう、ドームの半幅を逆算する"""
    H = C - ys
    t0 = (0.0 - ys) / H
    Wd = W / max((1.0 - t0 ** n_top), 1e-6) ** (1.0 / n_top)  # ドームの半幅（起点の高さでの幅）
    th = np.linspace(-0.5 * math.pi, 1.5 * math.pi, k + 1)
    c, s = np.cos(th), np.sin(th)
    up = s >= 0.0
    n = np.where(up, n_top, n_bot)
    x = Wd * np.sign(c) * np.abs(c) ** (2.0 / n)
    y = np.where(up, ys + H * np.abs(s) ** (2.0 / n), ys - (ys - F) * np.abs(s) ** (2.0 / n))
    poly = np.column_stack([x, y])
    seg = np.linalg.norm(np.diff(poly, axis=0), axis=1)
    cum = np.concatenate([[0.0], np.cumsum(seg)])
    fr = np.linspace(0.0, 1.0, M + 1) * cum[-1]
    pts = np.column_stack([np.interp(fr, cum, poly[:, 0]), np.interp(fr, cum, poly[:, 1])])
    pts[-1] = pts[0]
    t = np.roll(pts[:-1], -1, axis=0) - np.roll(pts[:-1], 1, axis=0)
    t = np.concatenate([t, t[:1]])
    nrm = np.column_stack([t[:, 1], -t[:, 0]])
    nrm /= np.maximum(np.linalg.norm(nrm, axis=1, keepdims=True), 1e-9)
    return pts, nrm


def displacement(P, N2):
    """岩肌の凹凸（m、+ が岩の中へ引っ込む向き）。火山岩の大きなうねりと、角ばった岩塊のこぶ"""
    y = P[:, 1]
    floor = np.maximum(-N2[:, 1], 0.0)
    d = 1.3 * fbm3(P, 0.04, 501, 3) + 0.6 * fbm3(P, 0.13, 502, 3)
    # こぶ（岩塊）：セルの中心ほど張り出し、セルの境目は割れ目として引っ込む
    F1, F2 = worley3(P, 0.55, 503, warp=0.8)
    d -= 0.45 * (1.0 - np.clip(F1, 0.0, 1.0)) ** 1.5
    d += 0.25 * sstep(0.18, 0.0, F2 - F1)
    # 水際の侵食のくびれ
    d += 0.5 * np.exp(-((y - 0.2) / 0.8) ** 2) * (1.0 - floor)
    # 底はなだらかに（砂利がたまる）
    d = d * (1.0 - 0.7 * floor) + 0.2 * np.sin(P[:, 2] * 0.45 + 2.0 * fbm3(P, 0.05, 507, 2)) * floor
    return d


def build_tube(rail):
    zs = np.linspace(CAVE_Z0, CAVE_Z1, int(round((CAVE_Z1 - CAVE_Z0) / DZ)) + 1)
    G = np.zeros((len(zs), M + 1, 3))
    base_y = np.zeros((len(zs), M + 1))
    for r, z in enumerate(zs):
        pts, n2 = profile(half_width(z), ceiling(z))
        P = np.column_stack([pts, np.full(len(pts), z)])
        d = displacement(P, n2)
        P[:, :2] += n2 * d[:, None]
        P[-1] = P[0]
        G[r] = P
        base_y[r] = pts[:, 1]
    # レールから岩肌まで十分離れているか
    rx = np.interp(zs, rail[:, 2], rail[:, 0])
    ry = np.interp(zs, rail[:, 2], rail[:, 1])
    dist = np.hypot(G[:, :, 0] - rx[:, None], G[:, :, 1] - ry[:, None]).min(axis=1)
    worst = int(np.argmin(dist))
    assert dist[worst] >= RAIL_CLEAR, f"z={zs[worst]:.1f} で岩肌がレールに {dist[worst]:.2f}m まで近い"
    print(f"tube: {len(zs)} rings x {M + 1} / rail clearance min {dist.min():.2f}m at z={zs[worst]:.0f}")
    return zs, G, base_y


def tube_normals(G):
    """筒全体でなめらかな法線（内向き）を先に決める。区画の境目・継ぎ目で陰影が切れないように"""
    R = G.shape[0]
    part = BPart(G.reshape(-1, 3), grid_tris(M, R - 1), None, cls="cavewall")
    orient_by(part, lambda c: np.column_stack([-c[:, 0], -2.0 - c[:, 1], np.zeros(len(c))]))
    P, N, _, _, _ = vertex_normals(part)
    return N.reshape(G.shape)


# ---------------------------------------------------------------------------
# セルノイズ（角ばった岩塊）
# ---------------------------------------------------------------------------
def worley3(P, freq, seed, warp=0.0):
    """3D のセルノイズ。(F1, F2) = いちばん近い / 2 番目に近い特徴点までの距離（セル単位）。
    warp > 0 なら位置をノイズでゆがめてから測る（石畳のような規則正しいセルにならないように）"""
    P = np.asarray(P, np.float64)
    if warp > 0.0:
        P = P + warp / freq * np.column_stack([fbm3(P, freq * 0.35, seed + 101 + k * 7, 2) for k in range(3)])
    Q = P * freq
    base = np.floor(Q).astype(np.int64)
    F1 = np.full(len(Q), 9.0)
    F2 = np.full(len(Q), 9.0)
    for dx in (-1, 0, 1):
        for dy in (-1, 0, 1):
            for dz in (-1, 0, 1):
                cx, cy, cz = base[:, 0] + dx, base[:, 1] + dy, base[:, 2] + dz
                fx = cx + _hash3(cx, cy, cz, seed)
                fy = cy + _hash3(cx, cy, cz, seed + 17)
                fz = cz + _hash3(cx, cy, cz, seed + 31)
                d = np.sqrt((Q[:, 0] - fx) ** 2 + (Q[:, 1] - fy) ** 2 + (Q[:, 2] - fz) ** 2)
                F2 = np.where(d < F1, F1, np.minimum(F2, d))
                F1 = np.minimum(F1, d)
    return F1, F2


# ---------------------------------------------------------------------------
# 材質（火山岩の海食洞）
# ---------------------------------------------------------------------------
ROCK_BLACK = np.array([0.040, 0.041, 0.045])
ROCK_GREY = np.array([0.115, 0.113, 0.118])
ROCK_BROWN = np.array([0.105, 0.080, 0.060])
ENC_OCHRE = np.array([0.24, 0.19, 0.08])     # 水際の黄土色の付着物
ENC_GREEN = np.array([0.10, 0.13, 0.05])     # 緑の藻・苔
UNDER = np.array([0.035, 0.060, 0.065])      # 水の中（青緑がかって暗い）
GRAVEL = np.array([0.11, 0.105, 0.095])


def entrance_weight(z):
    """入口（崖 A の口の裏 z = 185）と出口（崖 B の口の裏 z = 790）に近いほど 1。外の光で藻・苔が育つ"""
    return np.maximum(sstep(225.0, 188.0, z), sstep(750.0, 787.0, z))


def shade_volcanic(P, N, seed):
    """戻り値 (albedo, height[m], roughness)。N は面の外向き（＝通路の側）"""
    y, z = P[:, 1], P[:, 2]
    ny = N[:, 1]
    n1 = fbm3(P, 0.06, seed + 1, 4)
    n2 = fbm3(P, 0.25, seed + 2, 3)
    n3 = fbm3(P, 1.5, seed + 3, 2)
    Fa1, Fa2 = worley3(P, 1.1, seed + 4, warp=0.9)   # 1m 弱の岩塊（大きさも形もばらつかせる）
    Fb1, _ = worley3(P, 3.0, seed + 5, warp=0.6)     # 30cm ほどのこぶ
    dome_a = (1.0 - np.clip(Fa1, 0.0, 1.0)) ** 1.6
    dome_b = (1.0 - np.clip(Fb1, 0.0, 1.0)) ** 1.4
    # 岩塊の境目の割れ目（全部の境目に引くと石畳に見えるので、ノイズで半分ほどに間引く）
    crack = sstep(0.10, 0.0, Fa2 - Fa1) * sstep(-0.1, 0.3, fbm3(P, 0.3, seed + 11, 2))
    # 地の色：ほぼ黒〜濃い灰。岩塊の頂は少し明るく、割れ目は暗い
    col = mix(ROCK_BLACK, ROCK_GREY, np.clip(0.45 + 0.7 * n1 + 0.25 * n2, 0, 1))
    col = mix(col, ROCK_BROWN, np.clip(0.6 * fbm3(P, 0.03, seed + 6, 2), 0, 1) * 0.7)
    col = col * (0.8 + 0.35 * dome_a + 0.15 * dome_b)[:, None] * (1 - 0.35 * crack)[:, None]
    col = col * (0.9 + 0.2 * (0.5 + 0.5 * n3))[:, None]
    # 水際〜少し上の付着物（黄土色と緑のまだら）。入口の近くは外の光で高い所まで苔むす
    ent = entrance_weight(z)
    top = 1.4 + 5.0 * ent + 0.8 * fbm3(P, 0.2, seed + 7, 2)
    band = sstep(-0.4, 0.1, y) * sstep(top + 0.4, top - 0.6, y)
    patch = sstep(-0.15, 0.35, fbm3(P, 0.35, seed + 8, 3)) * band
    enc = mix(ENC_OCHRE, ENC_GREEN, np.clip(0.5 + 0.9 * fbm3(P, 0.15, seed + 9, 2) + 0.5 * ent, 0, 1))
    enc = enc * (0.7 + 0.5 * dome_b)[:, None]
    col = mix(col, enc, patch * 0.85)
    # 水の中：青緑がかって暗い。上を向いた深い面には砂利
    under = sstep(-0.2, -1.5, y)
    uw = UNDER * (0.7 + 0.6 * dome_a)[:, None] * (0.85 + 0.3 * (0.5 + 0.5 * n2))[:, None]
    col = mix(col, uw, under * 0.75)
    gravel = sstep(0.5, 0.85, ny + 0.15 * n2) * sstep(-12.0, -17.0, y)
    col = mix(col, GRAVEL * (0.7 + 0.6 * dome_b)[:, None], gravel)
    # 高さ（法線マップ）：岩塊のドーム・こぶ・割れ目
    height = 0.09 * dome_a + 0.035 * dome_b - 0.03 * crack + 0.06 * n2 + 0.012 * n3
    height = height * (1 - 0.6 * gravel)
    # ラフネス：濡れたこぶの頂だけつるつる（白い光の粒）。水の中と付着物の上はハイライト無し。
    # エンジンのハイライトは強さを下げられない（ラフネスは鋭さだけを変える）ので、光る所は面積の数 % の小さな点に絞る
    # （こぶの頂の上位 1 割ほど × 濡れたまだら 4 割ほど ＝ 面積の 3% 前後）
    wet_patch = sstep(-0.2, 0.3, fbm3(P, 0.12, seed + 10, 2) + 0.3 * sstep(3.0, 0.0, y))
    # 0.99〜0.5 の中間の値は鋭さが 0 近くなって広くぼやけたハイライトになるので、光る所は 0.1 前後へ一気に落とす
    glint = sstep(0.64, 0.68, dome_b) * sstep(0.45, 0.55, wet_patch) * (1 - under) * (1 - patch)
    rough = np.clip(1.0 - 0.9 * glint, 0.0, 1.0)
    return col, height, rough


def shade_cave(model: BakedModel, G_P, G_N, G_C):
    T = G_C.shape[0]
    filled = G_C >= 0
    P = G_P[filled].astype(np.float64)
    N = G_N[filled].astype(np.float64)
    for cid in np.unique(G_C[filled]):
        assert CLASSES[cid] in ("cavewall", "cavepillar"), CLASSES[cid]
    alb, hgt, rgh = shade_volcanic(P, N, model.params.get("seed", 0))
    A = np.zeros((T, T, 3))
    H = np.zeros((T, T))
    Rg = np.ones((T, T))
    A[filled] = alb
    H[filled] = hgt
    Rg[filled] = rgh
    return A, H, Rg, filled


# ---------------------------------------------------------------------------
# 区画
# ---------------------------------------------------------------------------
def grid_part(G, N, r0, r1, c0, c1, uv_scale=1.0) -> BPart:
    sub = G[r0:r1 + 1, c0:c1 + 1]
    nsub = N[r0:r1 + 1, c0:c1 + 1]
    nr, nc = sub.shape[0], sub.shape[1]
    # 横の展開 = 輪に沿った弧長（輪ごと）、縦の展開 = z
    seg = np.linalg.norm(np.diff(sub, axis=1), axis=2)
    u = np.concatenate([np.zeros((nr, 1)), np.cumsum(seg, axis=1)], axis=1)
    v = np.repeat(sub[:, :1, 2], nc, axis=1)
    pos = sub.reshape(-1, 3)
    tris = grid_tris(nc - 1, nr - 1)
    p = BPart(pos, tris, np.column_stack([u.reshape(-1), v.reshape(-1)]) * uv_scale, cls="cavewall")
    p.nrm = nsub.reshape(-1, 3)
    # 三角形の向きを法線にそろえる（write_glb でもそろえるが、焼き込みの前に合わせておく）
    a, b, c = pos[tris[:, 0]], pos[tris[:, 1]], pos[tris[:, 2]]
    fn = np.cross(b - a, c - a)
    bad = np.einsum("ij,ij->i", fn, p.nrm[tris[:, 0]] + p.nrm[tris[:, 1]] + p.nrm[tris[:, 2]]) < 0
    p.tris[bad] = p.tris[bad][:, ::-1]
    return p


def column_sectors(base_row):
    """輪の列を 底（右）/ 右の壁 / 天井 / 左の壁 / 底（左）に分ける列の境目。底（水の深い所）は解像度を半分に"""
    deep = base_row < -10.0
    a = int(np.argmax(~deep))
    b = len(base_row) - 1 - int(np.argmax(~deep[::-1]))
    p = a + (b - a) // 3
    q = a + 2 * (b - a) // 3
    return [(0, a, 0.5), (a, p, 1.0), (p, q, 1.0), (q, b, 1.0), (b, M, 0.5)]


def build_chunk(idx, zs, G, N, base_y, pillars):
    z0, z1 = CHUNKS[idx], CHUNKS[idx + 1]
    r0 = int(round((z0 - zs[0]) / DZ))
    r1 = int(round((z1 - zs[0]) / DZ))
    model = BakedModel(f"cave_{idx:02d}", tex=TEX, params={"seed": 700 + idx})
    rh = (r0 + r1) // 2
    for c0, c1, sc in column_sectors(base_y[rh]):
        # z の前後半に分けて、アトラスの矩形を正方形に近づける
        for a, b in ((r0, rh), (rh, r1)):
            model.add(grid_part(G, N, a, b, c0, c1, sc))
    waterline = {}
    for name, pl in sorted(pillars.items()):
        x, y, z = pl["pos"]
        if not (z0 <= z < z1):
            continue
        sx, sy, _ = pl["scale"]
        seed = sum(ord(ch) for ch in name) * 13 + int(name.rsplit("_", 1)[1])
        parts = rock_column((x, 0.0, z), FLOOR_Y - 1.5, y + sy * 0.5, sx * 0.5, seed=seed, nseg=24, lean=0.18,
                            jag=0.28, ledge=0.06, cls="cavepillar")
        for p in parts:
            model.add(p)
        wl = waterline_points(parts, 0.0)
        waterline[name] = round(float(np.max(np.hypot(wl[:, 0] - x, wl[:, 1] - z))), 3) if len(wl) else 0.0
    return model, waterline


def main(argv):
    names = [a for a in argv if not a.startswith("-")]
    os.makedirs(OUT, exist_ok=True)
    t0 = time.time()
    rail = load_rail()
    pillars = load_pillars()
    zs, G, base_y = build_tube(rail)
    N = tube_normals(G)
    print(f"pillars: {len(pillars)} ({time.time() - t0:.1f}s)")
    meta = {}
    if os.path.exists(META):
        with open(META, encoding="utf-8") as f:
            meta = json.load(f)
    meta.setdefault("chunks", {})
    meta.setdefault("pillar_waterline", {})
    for i in range(len(CHUNKS) - 1):
        name = f"cave_{i:02d}"
        if names and name not in names:
            continue
        model, waterline = build_chunk(i, zs, G, N, base_y, pillars)
        info = bake_and_write(model, OUT, shade_fn=shade_cave, far=False, rough=True)
        info.update({"z0": CHUNKS[i], "z1": CHUNKS[i + 1]})
        meta["chunks"][name] = info
        meta["pillar_waterline"].update({k: v for k, v in waterline.items() if v > 0})
        print(f"{name}: z {CHUNKS[i]:.0f}-{CHUNKS[i + 1]:.0f} {info['vertices']} verts / {info['triangles']} tris / "
              f"{info['px_per_m']} px/m / pillars {len(waterline)} {info['bake_sec']}s")
    # 共通の rough_none.png は seaworld 側のものを使うので、ここに出た分は消す
    stray = os.path.join(OUT, "rough_none.png")
    if os.path.exists(stray) and not os.environ.get("MODELGEN_OUT"):
        os.remove(stray)
    with open(META, "w", encoding="utf-8") as f:
        json.dump(meta, f, ensure_ascii=False, indent=1)


if __name__ == "__main__":
    main(sys.argv[1:])
