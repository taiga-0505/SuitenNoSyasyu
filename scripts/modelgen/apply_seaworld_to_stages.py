# -*- coding: utf-8 -*-
"""
水上ステージ（屋外区間）の地形を、箱プリミティブから seaworld のモデルへ差し替える。

  python scripts/modelgen/seaworld.py                      # 先にモデルを作る（Resources/model/seaworld/）
  python scripts/modelgen/seacave.py                       # 洞窟のモデル（Resources/model/seacave/）
  python scripts/modelgen/apply_seaworld_to_stages.py      # Stage1〜Stage5 に当てる
  python scripts/modelgen/apply_seaworld_to_stages.py Stage1

やること（何度実行しても同じ結果になる）:
  SeaRock* … PrimitiveMesh → ModelRenderer（searock_*.glb）。Transform・Collider・is_terrain はそのまま。
             モデルは ±0.5 の箱に正規化してあるので、旧プリミティブと同じ外接箱に収まる。
             水面の反射に使う半径は、箱の外接円ではなく岩の水際の実寸を water_obstacle_radius タグで渡す。
  Seabed*  … 同上（seabed.glb）。
  Cliff*_L / _R / _Arch … 見た目（PrimitiveMesh）だけ外し、当たり判定の箱として残す。
             代わりに Cliff*_Model（cliff_cave.glb、当たり判定なし）を 1 つ置く。
  島        … Island_* を SeaWorld フォルダの下に置く（当たり判定なし・背景）。レールから遠いものは palette_far.png で霞ませる。
  影        … 崖のモデル・島・海底は cast_shadow = 0（平行光源の影は原点の ±40m しか覆わないので、
              影キャスターの一覧に入れても描かれず、毎フレームの登録と判定の手間だけがかかる）。
  洞窟      … 壁・天井・床・岩柱（Channel* / Hall* / Lake* / Exit*）は見た目（PrimitiveMesh）だけ外し、当たり判定として残す。
              鍾乳石（Stalactite*、当たり判定なし）はエンティティごと消す。
              代わりに面の範囲にかかる洞窟の区画（seacave の cave_NN.glb、鍾乳石・岩柱込み）を SeaCave_NN として置く。
              水面から出る岩柱は、水際の実寸を water_obstacle_radius タグで渡す。
  カメラ    … farZ を FAR_Z へ広げる（far_z を持つ面だけ。洞窟の中の Stage3/4 は水中のフォグに合わせた値のまま）。
  水面      … 1000m 四方の水面が面の範囲を覆うよう、中心の z を面ごとに動かす（高さ y は変えない。water_z を持つ面だけ）。

generate_stages.py で面を作り直したときは、このスクリプトをもう一度実行すること。
"""
import json
import math
import os
import random
import re
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
SCENES = os.path.join(ROOT, "project", "Resources", "Scenes")
META = os.path.join(os.path.dirname(os.path.abspath(__file__)), "seaworld_meta.json")
CAVE_META = os.path.join(os.path.dirname(os.path.abspath(__file__)), "seacave_meta.json")
MODEL_DIR = "Resources/model/seaworld/"
CAVE_DIR = "Resources/model/seacave/"
TAG = "seaworld"  # このスクリプトが足したエンティティの目印

CLIFF_A_Z = 180.0
CLIFF_B_Z = 795.0
FAR_Z = 520.0
FAR_DIST = 170.0  # レールからこれより遠い島は霞ませる（<name>_far.jpg）

# 面ごとの設定。water_z = 水面の中心 z（1000m 四方。面の始点〜終点＋farZ をほぼ覆う位置）
# islands / water_z / far_z が None の面は、島を置かず・水面とカメラの farZ を変えない（洞窟の中の面）
STAGES = {
    "Stage1": {"water_z": 150.0, "islands": "A", "far_z": FAR_Z, "water_glow": False},
    "Stage2": {"water_z": 150.0, "islands": "A", "far_z": FAR_Z, "water_glow": False},
    "Stage3": {"water_z": None, "islands": None, "far_z": None, "water_glow": True},
    "Stage4": {"water_z": None, "islands": None, "far_z": None, "water_glow": True},
    "Stage5": {"water_z": 1000.0, "islands": "B", "far_z": FAR_Z, "water_glow": False},
}
# 洞窟の区画を置く範囲：レールの始点の手前〜終点の先（generate_stages.py の WINDOW_BEHIND / WINDOW_AHEAD）
WINDOW_BEHIND = 40.0
WINDOW_AHEAD = 260.0

# 穴澗（ツヅラ沢の青の洞窟）のように、洞窟の水が下から青く光る見た目
# 水の自己発光（WaterComponent::glowColor。rgb: 色、a: 強さ）。洞窟の中の面では常に、
# 屋外 ⇔ 洞窟を行き来する面（Stage2 / Stage5）では CaveLightZoneScript が洞窟側へ進むほど強める
WATER_GLOW_ON = [0.04, 0.42, 0.85, 0.8]
WATER_GLOW_OFF = [0.04, 0.42, 0.85, 0.0]
# 水面のすぐ上に並べる青い点光源（水の光が壁・天井を下から照らす照り返しの代わり）
GLOW_LIGHT_STEP = 30.0
GLOW_LIGHT = {"visible": True, "color": [0.25, 0.70, 1.0, 1.0], "intensity": 1.1, "radius": 30.0, "decay": 1.6,
              "castShadow": False}

# 島の配置（ワールド座標）。(モデル, x, z, 向き rad, 一様スケール)
# 外洋 A：崖 A（z = 180、両端は奥へ回り込む）の手前。
# カメラの縦画角は 0.45rad（横 ≒ ±22°）と狭く、正面は崖がふさぐので、崖の手前にも小島を置いて
# 崖を背にした島影が正面に入るようにしている。左右の島は視点を振ったとき（maxYawDeg = 80）に見える。
ISLANDS_A = [
    ("island_stacks", 88.0, -8.0, 1.2, 0.9),
    ("island_large", -135.0, 35.0, 0.6, 1.0),
    ("island_low", -66.0, 112.0, 0.3, 1.0),
    ("island_medium", 98.0, 72.0, 2.0, 0.9),
    ("island_low", 54.0, 150.0, 0.8, 1.0),      # 崖の手前（正面の視界に入る）
    ("island_stacks", -60.0, 146.0, 4.4, 0.8),  # 同上
    ("island_stacks", -98.0, -62.0, 3.3, 0.8),
    ("island_large", 245.0, -30.0, 2.6, 0.9),
    ("island_medium", -225.0, 150.0, 4.0, 1.2),
    ("island_large", 340.0, 300.0, 1.1, 1.3),   # 崖の東端の向こうに覗く
    ("island_stacks", -310.0, 330.0, 5.2, 1.2),  # 崖の西端の向こうに覗く
]
# 外洋 B：崖 B（z = 795）を抜けた先
ISLANDS_B = [
    ("island_stacks", 78.0, 880.0, 0.4, 1.0),
    ("island_large", -150.0, 930.0, 2.2, 1.0),
    ("island_low", -72.0, 1012.0, 1.0, 1.0),
    ("island_medium", 125.0, 1045.0, 3.1, 1.1),
    ("island_large", 40.0, 1300.0, 0.9, 1.3),   # 最後に正面に見える大きな島
    ("island_stacks", -170.0, 1185.0, 5.0, 1.1),
    ("island_medium", 240.0, 1200.0, 1.7, 1.2),
    ("island_low", 205.0, 905.0, 2.4, 1.1),
]
# 当たり判定を持たない遠景なので、レールのどの点からも十分離れていることだけ確認する
RAIL_X_HALF = 10.0


def model_renderer(name, far=False):
    """seaworld のモデル。法線マップ・ラフネスはモデルごとの焼き込み。far なら縮小して霞ませた albedo に差し替える"""
    return {"type": "ModelRendererComponent", "enabled": True,
            "data": {"blendMode": 0, "color": [1.0, 1.0, 1.0, 1.0], "environmentCoeff": 0.0,
                     "lightingMode": 2,  # Half Lambert（旧プリミティブの屋外の岩と同じ）
                     "modelPath": MODEL_DIR + name + ".glb",
                     "normalMapPath": MODEL_DIR + name + "_normal.jpg",
                     "roughnessMapPath": MODEL_DIR + "rough_none.png",  # 全面ハイライト無し（共通の 4x4）
                     "texturePath": MODEL_DIR + name + "_far.jpg" if far else "", "visible": True}}


def transform(pos, rot=(0.0, 0.0, 0.0), scale=(1.0, 1.0, 1.0)):
    return {"type": "TransformComponent", "enabled": True,
            "data": {"position": [float(x) for x in pos], "rotation": [float(x) for x in rot],
                     "scale": [float(x) for x in scale]}}


def comp(e, typ):
    return next((c for c in e["components"] if c["type"] == typ), None)


def rail_points(entities):
    cam = next((e for e in entities if e["name"] == "Camera"), None)
    if not cam:
        return []
    for c in cam["components"]:
        if c["type"] == "NativeScriptComponent":
            for sd in c["data"].get("scriptDataList", []):
                if isinstance(sd, dict) and "waypoints" in sd:
                    return [w["pos"] for w in sd["waypoints"]]
    return []


def searock_variant(k, scale):
    sx, sy, sz = (abs(v) for v in scale)
    aspect = sy / max(sx, sz)
    if aspect >= 1.95:
        return "searock_stack"
    return ("searock_twin", "searock_boulder", "searock_stack")[k % 3]


def waterline_radius(meta, model, scale, yaw):
    """岩の水際の外接半径（m）。モデルの水際の点を Transform で伸ばして測る"""
    pts = meta[model]["waterline"]
    sx, _, sz = (abs(v) for v in scale)
    c, s = math.cos(yaw), math.sin(yaw)
    r = 0.0
    for x, z in pts:
        x2, z2 = x * sx, z * sz
        # 向きを変えても原点からの距離は同じ（回転は Transform の scale の後）
        r = max(r, math.hypot(x2 * c + z2 * s, -x2 * s + z2 * c))
    return r


# ---------------------------------------------------------------------------
# 洞窟（seacave の区画モデル）
# ---------------------------------------------------------------------------
CAVE_SHELL = re.compile(r"^(Channel|Hall|Lake|Exit)(Wall|Ceiling|Floor|End)_")
CAVE_PILLAR = re.compile(r"^(ChannelRock|HallRock|HallPillar|LakePillar|LakeRock)_\d+$")
STALACTITE = re.compile(r"^Stalactite\d+_\d+$")
OLD_CAVE_TAG = "seaworld_cave_merged"  # 旧版（Stage1 の箱を 1 モデルにまとめていた頃）の目印


def fit_cave_box(e):
    """壁・天井・床の当たり判定の箱を、seacave の断面（水面での半幅・天井の高さ）に合わせて動かす。
    z（区間）は変えない。何度実行しても同じ結果になるよう、名前と z だけから決める"""
    from seacave import ceiling, half_width
    tr = comp(e, "TransformComponent")["data"]
    z = tr["position"][2]
    kind = CAVE_SHELL.match(e["name"]).group(2)
    W = half_width(z)
    if kind == "Wall":
        side = -1.0 if "Wall_L" in e["name"] else 1.0
        tr["position"][0] = side * (W + 4.0)       # 厚さ 8m の箱の内面を岩肌に合わせる
    elif kind == "Ceiling":
        tr["position"][1] = ceiling(z) + 4.0       # 厚さ 8m の箱の下面を天井のいちばん高い所に合わせる
        tr["scale"][0] = W * 2.0 + 10.0
    elif kind == "Floor":
        tr["scale"][0] = W * 2.0 + 10.0


def apply_cave(ents, cave_meta, parent_guid, new_guid, log):
    rail = rail_points(ents)
    lo = min(p[2] for p in rail) - WINDOW_BEHIND
    hi = max(p[2] for p in rail) + WINDOW_AHEAD
    stripped = removed = 0
    keep = []
    for e in ents:
        n = e["name"]
        if STALACTITE.match(n):
            removed += 1
            continue  # 当たり判定なしの見た目だけの物。区画モデルに入っている
        e.get("tags", {}).pop(OLD_CAVE_TAG, None)
        if CAVE_SHELL.match(n) or CAVE_PILLAR.match(n):
            before = len(e["components"])
            e["components"] = [c for c in e["components"] if c["type"] != "PrimitiveMeshComponent"]
            stripped += before != len(e["components"])
            if CAVE_SHELL.match(n):
                fit_cave_box(e)
            r = cave_meta["pillar_waterline"].get(n)
            if r and e.get("tags", {}).get("is_terrain"):
                e["tags"]["water_obstacle_radius"] = int(round(r * 10.0))
        keep.append(e)
    ents[:] = keep
    added = []
    for name, info in sorted(cave_meta["chunks"].items()):
        if info["z1"] < lo or info["z0"] > hi:
            continue
        mr = model_renderer(name)
        mr["data"]["modelPath"] = CAVE_DIR + name + ".glb"
        mr["data"]["normalMapPath"] = CAVE_DIR + name + "_normal.jpg"
        mr["data"]["roughnessMapPath"] = CAVE_DIR + name + "_rough.png"  # 濡れた岩の頂だけハイライト
        # Half Lambert（既定の 2 のまま）。Lambert だと明暗の境目が硬く、影の無い日光が入口の凹凸の壁をかすめる所で
        # 炎のような模様が出た。洞窟の暗さは環境光の弱さで十分に出る
        # 影は落とさない：筒の内側に自分の影を落とすと、ヘッドライトの影で壁に細かい縞（シャドウアクネ）が出た
        ents.append({"active": True, "guid": new_guid(), "isFolder": False, "locked": False,
                     "name": "SeaCave_" + name.split("_")[1], "parentGuid": parent_guid, "tags": {TAG: 1, "cast_shadow": 0},
                     "visible": True, "components": [transform((0.0, 0.0, 0.0)), mr]})
        added.append(name)
    # 水の光の照り返し：水面のすぐ上の青い点光源（当たり判定なし・影なし）
    from seacave import CAVE_Z0, CAVE_Z1
    n_light = 0
    z = CAVE_Z0 + 10.0
    while z < CAVE_Z1:
        if lo <= z <= hi:
            n_light += 1
            ents.append({"active": True, "guid": new_guid(), "isFolder": False, "locked": False,
                         "name": f"CaveGlow_{int(z)}", "parentGuid": parent_guid, "tags": {TAG: 1}, "visible": True,
                         "components": [transform((0.0, 0.6, z)),
                                        {"type": "PointLightComponent", "enabled": True, "data": dict(GLOW_LIGHT)}]})
        z += GLOW_LIGHT_STEP
    log.append(f"Cave: 見た目を外した箱 {stripped} 個 / 消した鍾乳石 {removed} 個 / 区画 {', '.join(added) or 'なし'}"
               f"（z {lo:.0f}〜{hi:.0f}）/ 青い光 {n_light} 個")


def apply(stage, meta, cave_meta):
    path = os.path.join(SCENES, stage + ".json")
    with open(path, encoding="utf-8") as f:
        d = json.load(f)
    ents = d["entities"]
    conf = STAGES[stage]
    # 以前の実行で足したものを消す（やり直せるように）
    ents[:] = [e for e in ents if not e.get("tags", {}).get(TAG)]
    rng = random.Random("seaworld-" + stage)
    used = {e["guid"] for e in ents}

    def new_guid():
        while True:
            g = rng.randrange(10 ** 17, 2 ** 63 - 1)
            if g not in used:
                used.add(g)
                return g

    # 足した物（崖のモデル・島）は専用のフォルダへ。Hierarchy の目のアイコン 1 つで消せるので、
    # 負荷の比較（水面や空は Field にあるので Field ごと消すと比較にならない）がしやすい
    world = {"active": True, "guid": new_guid(), "isFolder": True, "locked": False, "name": "SeaWorld",
             "parentGuid": 0, "tags": {TAG: 1}, "visible": True, "components": []}
    ents.append(world)
    log = []

    # --- 海の岩・海底 ---
    for e in ents:
        n = e["name"]
        if not (n.startswith("SeaRock") or n.startswith("Seabed")):
            continue
        tr = comp(e, "TransformComponent")["data"]
        if n.startswith("SeaRock"):
            # 名前の番号で決める（隣の面にも同じ岩が入るので、どの面でも同じ見た目になるように）
            k = int(re.search(r"(\d+)$", n).group(1)) + (0 if "SeaRockA" in n else 1)
            model = searock_variant(k, tr["scale"])
            # 箱の外接箱は y 軸まわりに π 回しても変わらないので、当たり判定はそのまま
            tr["rotation"] = [0.0, math.pi if k % 2 else 0.0, 0.0]
            r = waterline_radius(meta, model, tr["scale"], tr["rotation"][1])
            e["tags"]["water_obstacle_radius"] = int(round(r * 10.0))
        else:
            model = "seabed"
            e["tags"]["cast_shadow"] = 0  # 水深 30m の海底の影は見えない
        e["components"] = [c for c in e["components"]
                           if c["type"] not in ("PrimitiveMeshComponent", "ModelRendererComponent")]
        e["components"].append(model_renderer(model))
        log.append(f"{n} -> {model}")

    # --- 崖 ---
    cliffs = {}
    for e in ents:
        n = e["name"]
        if n.startswith("Cliff") and n.split("_")[-1] in ("L", "R", "Arch"):
            prefix = n.rsplit("_", 1)[0]
            e["components"] = [c for c in e["components"] if c["type"] != "PrimitiveMeshComponent"]
            cliffs[prefix] = comp(e, "TransformComponent")["data"]["position"][2]
            if n.endswith("_Arch"):
                # 口の上の当たり判定：崖のモデルの口（ARCH_TOP）に合わせて下げる。上端は崖の裏面の高さ（26m）
                from seaworld import ARCH_TOP
                tr = comp(e, "TransformComponent")["data"]
                bottom, top = ARCH_TOP - 1.0, 26.0
                tr["position"][1] = (bottom + top) * 0.5
                tr["scale"][1] = top - bottom
    for prefix, z in sorted(cliffs.items()):
        yaw = 0.0 if prefix.endswith("A") else math.pi  # B は洞窟の内側から外へ出る向き
        ents.append({"active": True, "guid": new_guid(), "isFolder": False, "locked": False,
                     "name": prefix + "_Model", "parentGuid": world["guid"], "tags": {TAG: 1, "cast_shadow": 0},
                     "visible": True,
                     "components": [transform((0.0, 0.0, z), (0.0, yaw, 0.0)), model_renderer("cliff_cave")]})
        log.append(f"{prefix}_L/_R/_Arch: 見た目を外して当たり判定だけ残す / {prefix}_Model を追加")

    # --- 島 ---
    rail = rail_points(ents)
    layout = {"A": ISLANDS_A, "B": ISLANDS_B}.get(conf["islands"], [])
    if stage == "Stage2":
        layout = [i for i in layout if i[2] >= 60.0]  # 洞窟へ入る前に視界に入るものだけ
    for idx, (model, x, z, yaw, s) in enumerate(layout if conf["islands"] else []):
        reach = max(abs(v) for v in meta[model]["bounds"][0] + meta[model]["bounds"][1][::2]) * s
        dist = min(math.hypot(x - p[0], z - p[2]) for p in rail) if rail else 1e9
        near_x = min(abs(x - p[0]) for p in rail) if rail else 1e9
        assert near_x - reach > RAIL_X_HALF or dist - reach > RAIL_X_HALF, f"{model} がレールに近すぎる"
        far = dist > FAR_DIST
        ents.append({"active": True, "guid": new_guid(), "isFolder": False, "locked": False,
                     "name": f"Island_{idx + 1}_{model.split('_', 1)[1]}", "parentGuid": world["guid"],
                     "tags": {TAG: 1, "cast_shadow": 0}, "visible": True,
                     "components": [transform((x, 0.0, z), (0.0, yaw, 0.0), (s, s, s)), model_renderer(model, far)]})
        log.append(f"Island_{idx + 1}: {model} at ({x:.0f}, {z:.0f}) dist={dist:.0f}m{' far' if far else ''}")

    # --- 洞窟 ---
    apply_cave(ents, cave_meta, world["guid"], new_guid, log)

    # --- 水の発光（穴澗の青い水）---
    for e in ents:
        wc = comp(e, "WaterComponent")
        if wc:
            wc["data"]["glowColor"] = list(WATER_GLOW_ON if conf["water_glow"] else WATER_GLOW_OFF)
        nsc = comp(e, "NativeScriptComponent")
        if nsc and "CaveLightZoneScript" in nsc["data"].get("scriptTypeNames", []):
            for sd in nsc["data"]["scriptDataList"]:
                for side in ("a", "b"):
                    if isinstance(sd.get(side), dict):
                        sd[side]["waterGlow"] = list(WATER_GLOW_ON if sd[side].get("cave") else WATER_GLOW_OFF)
    log.append(f"Water.glow = {'洞窟（常に）' if conf['water_glow'] else '屋外（洞窟の区間は CaveLightZoneScript で）'}")

    # --- カメラの描画距離・水面の位置 ---
    for e in ents:
        if e["name"] == "Camera" and conf["far_z"] is not None:
            cc = comp(e, "CameraComponent")
            if cc:
                cc["data"]["farZ"] = conf["far_z"]
        if e["name"] == "Water" and comp(e, "WaterComponent") and conf["water_z"] is not None:
            comp(e, "TransformComponent")["data"]["position"][2] = conf["water_z"]
    log.append(f"Camera.farZ = {conf['far_z'] or '変えない'} / Water.z = {conf['water_z'] or '変えない'}")

    with open(path, "w", encoding="utf-8", newline="\r\n") as f:
        json.dump(d, f, ensure_ascii=False, indent=2)
    print(f"== {stage}")
    for line in log:
        print("  " + line)


def main():
    with open(META, encoding="utf-8") as f:
        meta = json.load(f)
    with open(CAVE_META, encoding="utf-8") as f:
        cave_meta = json.load(f)
    names = sys.argv[1:] or list(STAGES)
    for n in names:
        apply(n, meta, cave_meta)
    # 旧版の洞窟まとめモデル（Stage1）は使わなくなった
    for ext in (".glb", ".png"):
        p = os.path.join(ROOT, "project", "Resources", "model", "seaworld", "cave_backdrop_Stage1" + ext)
        if os.path.exists(p):
            os.remove(p)


if __name__ == "__main__":
    main()
