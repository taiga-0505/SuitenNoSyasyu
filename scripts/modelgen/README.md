# modelgen — タコ・鳥・船のモデル生成

プリミティブで代用していた敵・タイトルのタコを、スキン付き glTF（.glb）に置き換えるためのスクリプト。
形・骨・アニメーションをすべて Python で手続き的に作っている（Blender 不要）。

| ファイル | 役割 |
| --- | --- |
| `gltfgen.py` | 形の部品（楕円体・筒・箱・断面のロフト）、パレットテクスチャ、スキン付き .glb の書き出し |
| `models.py` | タコ / 鳥 / 船の定義。実行すると `project/Resources/model/{octopus,bird,ship}/` に .glb と palette.png を出す |
| `preview.py` | 書き出した .glb を glTF の仕様どおりに読み直してスキニングし、静止画で確認する |
| `apply_models_to_stages.py` | Stage*.json の WaveSpawner（タコ・鳥・船）を modelPath 付きに切り替える（当たり判定の大きさは維持） |

```
python scripts/modelgen/models.py                        # 全部
python scripts/modelgen/models.py octopus octopus_enemy  # 名前を並べるとそれだけ（MODELGEN_OUT=<フォルダ> で出力先を変えられる）
python scripts/modelgen/preview.py project/Resources/model/bird/bird.glb out.png Flap 0,0.1,0.2 front,iso,top
```

## 決まりごと

- 座標はエンジン空間（+X 右 / +Y 上 / +Z 前）で作り、書き出し時に z を反転して glTF にする
  （Assimp の MakeLeftHanded で戻るので、ここで作った座標がそのままエンジンのモデルローカルになる）。
- 色はパレットテクスチャ（1 行 = 1 色 or 2〜3 色のグラデーション。`Palette.add(name, a, b, mid=...)`）。
  エンジンは頂点カラー・マテリアル色を読まないため。タコのまだら模様は、頂点ごとにノイズで帯の位置
  （濃い斑 0 … 地の色 0.5 … 淡い腹 1）を決めて出している。
- タコはセミリアル（外套膜のいぼ・しわ、金色の目と横長の瞳、目の上の突起、先細りの長い足、足の裏の 2 列の吸盤、
  足の付け根の傘膜）。形を変えても骨の名前・rest の位置は変えないこと（3 つのスクリプトが骨を上書きしている）。
- アニメーションは全ジョイントの T/R/S を毎キー書く（エンジンは空のキー列を扱えない）。
- クリップの並び順 = スクリプトの AnimationClip の index。並びを変えたらスクリプトも直すこと。

| モデル | 単位 / 原点 | 骨 | クリップ（index 順） | 使う所 |
| --- | --- | --- | --- | --- |
| `octopus/octopus.glb` | 胴の幅 ≒ 1 / 足の付け根 | head, mantle, eye_L/R, pupil_L/R, leg{t}_{k}（すべて root 直下） | Idle, Jet, Windup, Spit | TitleOctopusScript / SharkChaseCutscene（骨を毎フレーム上書き） |
| `octopus/octopus_enemy.glb` | 同上 / 胴の中心（0.3 下げてある） | 同上 | 同上 | OctopusEnemyScript（enemyScale 2.4） |
| `bird/bird.glb` | 胴の半長 = 1 / 胴の中心 | body, head, tail, wing_R1/R2, wing_L1/L2 | Flap, Cruise, Windup, Throw, Fall, Float, Glide | BirdEnemyScript（enemyScale 0.95）/ TitleAmbientScript のカモメ |
| `ship/ship.glb` | m / 船体の中心（喫水 ≒ y 0） | hull, sail, flag_0..3 | Sail | ShipVisualScript（enemyScale 1）/ TitleAmbientScript の船（scale 0.53） |

スクリプトから骨を直接動かすときは `Chaso::SetModelJointOverride`（RenderCommon.h）を使う。

## seaworld — 水上ステージ（外洋）の地形

箱プリミティブだった屋外の地形（海の岩・海底・洞窟の口の崖）と遠景の島を、手続き生成のモデルにしたもの。
**1 モデル = 1 メッシュ = 1 マテリアル**（描画コマンドの数＝CPU 負荷は箱のときと同程度）で、
質感はモデルごとに焼き込んだテクスチャ（albedo / 法線 / ラフネス）、形はポリゴン数（GPU）で出す。

| ファイル | 役割 |
| --- | --- |
| `seaworld.py` | 地形モデルの形と、焼き込みの材質（岩の節理・地層・濡れた水際・海藻・地衣類・草・砂）。`project/Resources/model/seaworld/` に書き出す |
| `terrainbake.py` | なめらかな法線、モデル専用 UV のアトラス詰め、UV 空間へのラスタライズ（画素ごとのワールド位置・法線）、glb 書き出し |
| `apply_seaworld_to_stages.py` | Stage1〜Stage5 へ当てる（屋外の地形＋洞窟の区画。何度実行しても同じ結果。`generate_stages.py` で作り直したら再実行） |
| `seaworld_preview.py` | モデル単体、またはステージ JSON を指定したカメラ位置から静止画にする（法線マップ込み。エンジンを起動せずに確かめる用） |

```
python scripts/modelgen/seaworld.py                 # 全部で 2〜3 分
python scripts/modelgen/apply_seaworld_to_stages.py
python scripts/modelgen/seaworld_preview.py scene Stage1 out.png 0,2,-50 0 -2   # x,y,z  yaw(度)  pitch(度)
```

| モデル | 単位 / 原点 | テクスチャ | 使う所 |
| --- | --- | --- | --- |
| `searock_stack / _twin / _boulder` | **±0.5 の箱に正規化** / 箱の中心（= 水面） | 1024 | SeaRock*（旧プリミティブの Transform・Collider をそのまま使う） |
| `seabed` | 同上 | 1024 | SeabedA / SeabedB |
| `cliff_cave` | m / 旧 Cliff の中心（x 0・水面・厚み 10m の中央）。前面は -z | 2048（約 10px/m） | CliffA_Model（向き 0）/ CliffB_Model（向き π） |
| `island_large` | m / 島の中心（水面） | 2048 | Island_*（当たり判定なし） |
| `island_medium / _low / _stacks` | 同上 | 1024 | 同上 |

モデルごとに `<name>.glb`・`<name>_albedo.jpg`（glb が参照）・`<name>_normal.jpg`（normalMapPath）・
共通の `rough_none.png`（roughnessMapPath。4x4 の白＝ハイライト無し）・`<name>_far.jpg`（遠景用に縮小して霞ませた albedo。texturePath で差し替え）を出す。

- **法線マップとラフネスは sRGB でエンコードして保存している。** ModelRenderer の normalMapPath / roughnessMapPath は
  `Chaso::LoadTex(path)`（既定 srgb = true）で読まれ、読み込み時に sRGB → リニアへ変換されるため。
  エンジン側を `srgb = false` で読むように直したら、`terrainbake.py` / `seaworld.py` の `save_rgb(..., encode_srgb=True)` を
  法線・ラフネスだけ `False` に戻すこと。
- 法線マップの接空間はシェーダが ddx/ddy から作る（T = dP/du, B = dP/dv）。接線は glb に入れていない。
- 崖の口は外側が幅 22m・高さ 17.5m、奥（z = +5）で洞窟の断面（幅 17m・高さ 11.5m）へ絞る漏斗状。
  崖の裏面は洞窟の外殻（`cave_shell`、|x| ≦ 26・y ≦ 21）を覆う |x| ≦ 34・y ≦ 26 まで張ってある。
  洞窟の幅や天井を変えたら `seaworld.py` の BACK_* と裏面の範囲も合わせること。
- 旧 CliffA_L / _R / _Arch は見た目だけ外し、当たり判定の箱として残している。
- 岩は当たり判定の箱を変えずに見た目だけ替えるので、水面の反射に使う半径は `water_obstacle_radius` タグ（10 倍の整数）で
  岩の水際の実寸を渡している。
- 水面（1000m 四方）は面の範囲を覆うよう中心の z を動かしている（Stage1/2 = 150、Stage5 = 1000）。カメラの farZ は 520。
  洞窟の中の Stage3 / Stage4 は水面・farZ を変えず、島も置かない（崖 B・海底・海の岩だけ当てる）。

## seacave — 洞窟（岩窟水道 → 広間 → 水没した通路 → 地底湖 → 出口の水路）

30m ごとの箱（壁・天井・床）＋円錐の鍾乳石＋箱の岩柱で組んでいた洞窟を、手続き生成のモデルにしたもの。
見た目の手本は北海道福島町・岩部海岸の海食洞「ツヅラ沢の穴澗（青の洞窟）」（参考写真と出典は `Reference/`）。

- 形：小さな口の奥が、天井の低い・横に広い平たいドーム（実物は口 高さ約 3.5m × 幅約 7.5m、中は奥行き約 80m・幅最大約 45m・高さ約 11m）。
  両側は壁を立てずに天井がそのまま水面へ下りる。区間ごとの水面での半幅・天井の高さは `seacave.py` の
  `half_width_raw` / `ceiling_raw`（水道 22m / 9.5m、広間 24m / 11m、水没した通路 16m / 2.5m、地底湖 24m / 11m、出口 18m / 9m）。
- 岩肌：黒〜濃い灰の火山岩。角ばった岩塊とこぶ（ゆがめたセルノイズ）を形と法線マップの両方に入れ、
  こぶの頂だけラフネスを下げて濡れた光の粒を出す。水際と入口・出口の近くには黄土色〜緑の付着物。鍾乳石は無い。
- 青い水：水面の `glowColor`（エンジンの WaterComponent に足した自己発光）と、水面のすぐ上に 30m おきに置く
  青い点光源（CaveGlow_z。水の光の照り返しの代わり）で出す。Stage3 / Stage4 は常に光らせ、
  Stage2 / Stage5 は CaveLightZoneScript の `waterGlow` で洞窟側へ進むほど強める。
- 口：`seaworld.py` の崖（cliff_cave）の口を低く小さくした（外側 半幅 8.5m・高さ 9m、裏側 半幅 7m・高さ 7.5m）。

```
python scripts/modelgen/seaworld.py cliff_cave      # 崖（口の大きさを変えたとき）
python scripts/modelgen/seacave.py                  # 全 9 区画で 10 分ほど
python scripts/modelgen/seacave.py cave_03          # 1 区画だけ
python scripts/modelgen/apply_seaworld_to_stages.py
```

| モデル | 範囲 (z) | テクスチャ | 使う所 |
| --- | --- | --- | --- |
| `seacave/cave_00〜08` | 185〜790（崖 A の裏面〜崖 B の裏面） | albedo 2048（約 20px/m）/ 法線・ラフネス 1024 | SeaCave_NN（原点・回転なし・スケール 1。レールの始点 -40m〜終点 +260m にかかる区画だけ置く） |

- 座標はワールドそのまま（m）。筒の端は崖のモデルの裏面（|x| ≦ 34・y ≦ 26）で塞がれる。
- 当たり判定の箱は見た目だけ外して残す。壁（*Wall_L/R）は水面での岩肌の位置へ、天井（*Ceiling）は天井のいちばん高い所へ、
  `apply_seaworld_to_stages.py` が動かす（`generate_stages.py` の値は上書きされる）。ドームの肩（天井が水面へ下りる所）は
  箱より内側に岩肌があるので、そこだけ見た目と当たり判定がずれる。崖の口の上の箱（Cliff*_Arch）も口の高さに合わせて下げる。
- 鍾乳石（Stalactite*、当たり判定なし）はエンティティごと消す。
- 岩柱の位置・大きさはステージ JSON の箱から読む。水面から出る岩柱は水際の実寸を `seacave_meta.json` に出し、
  `water_obstacle_radius` タグで渡す。
- レールから岩肌まで 4m 以上あることを生成時に assert で確かめる。
- **区画は `cast_shadow = 0`。** 筒の内側に自分の影を落とすと、ヘッドライトの影で壁に細かい縞（シャドウアクネ）が出たため。
- ライティングは Half Lambert。Lambert だと明暗の境目が硬く、影の無い日光が入口の凹凸の壁をかすめる所で炎のような模様が出たため。
- ラフネス（`cave_NN_rough.png`）は法線と同じく sRGB でエンコードしている（`Chaso::LoadTex` が sRGB として読むため）。0 = つるつる、1 = ハイライト無し。
  **PNG で保存すること。** シェーダは 0.99 を超えたときだけハイライトを消すので、JPEG で白が 0.98 に落ちると面全体にぼやけたハイライトが乗る。
  中間の値（0.5〜0.99）も同じくぼやけるので、光らせる所は 0.1 前後へ一気に落とす。
