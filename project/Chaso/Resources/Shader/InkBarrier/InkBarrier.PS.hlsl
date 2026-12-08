#include "../Fullscreen/Fullscreen.hlsli"

// ============================================================================
// InkBarrier（墨のバリア）
//   自機（タコ）が墨隠れで張る、薄い墨の膜のバリアを内側から見た画面（inkbarrier PSO）。
//   テクスチャは使わず、低周波ノイズと六角形の網目だけで作る。
//
//   - 墨の膜（wash）: 画面全体に薄い墨を流す。濃淡はドメインワープした fBm で、
//                     水に溶いた墨のようにゆっくり渦を巻く。中央は薄く、外周ほど濃い。
//   - 縁の滲み（bleed）: 外周は墨がまだらに溜まり、不規則な形で内側へ滲み込む。
//   - 網目（hex） : 墨の濃い線で六角形の網目を描き（外周ほど大きく曲げる＝ドームの内側）、
//                   線の脇にだけごく薄い光沢を乗せて「膜が張っている」ことを見せる。
//   - 張る瞬間    : front が 0 → 1.35 へ進むあいだ、中央から外へ墨が広がる。先頭は濃い墨の輪。
//   - 屈折        : 膜越しに見るので、外周の景色をわずかに内側へ縮める。
//   - 直前回避    : just が上がると、網目の光沢が金色になる。
//
//   パラメータは b0 のルート定数 4 つで足りるので専用 CBuffer は持たない。
//   積む順は景色系（Underwater など）より後、InkOverlay（レンズの表面）より前。
// ============================================================================

Texture2D<float4> gTexture : register(t0);
SamplerState gSamplerClamp : register(s2); // リニア＋クランプ

// PostEffectConstants (b0)
cbuffer InkBarrierParams : register(b0) {
    float strength; ///< 全体の濃さ（0: なし 〜 1: 張りきった状態）
    float front;    ///< 墨が広がった範囲（0: 中央だけ 〜 1.35 以上: 画面全体。画面の角 = 1）
    float just;     ///< 直前回避の色（0: 墨のまま 〜 1: 網目が金）
    float time;     ///< 経過時間（秒。PostProcess の内部時間）
};

/// @struct PixelShaderOutput
/// @brief ピクセル出力
struct PixelShaderOutput {
    float4 color : SV_TARGET0; ///< 出力色
};

/// @brief 2D 座標から 0〜1 の擬似乱数を作る（格子点・セル番号用）
/// @param p 入力座標
/// @return 0〜1 の擬似乱数
float Hash21(float2 p) {
    p = frac(p * float2(127.1f, 311.7f));
    p += dot(p, p + 45.32f);
    return frac(p.x * p.y);
}

/// @brief 値ノイズ（格子点の乱数を滑らかに補間）
/// @param p 入力座標
/// @return 0〜1 のノイズ値
float ValueNoise(float2 p) {
    float2 i = floor(p);
    float2 f = frac(p);
    float2 u = f * f * (3.0f - 2.0f * f);
    float a = Hash21(i);
    float b = Hash21(i + float2(1.0f, 0.0f));
    float c = Hash21(i + float2(0.0f, 1.0f));
    float d = Hash21(i + float2(1.0f, 1.0f));
    return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

/// @brief 4 オクターブの fBm（低周波のなめらかな濃淡）
/// @param p 入力座標
/// @return おおむね 0〜1
float Fbm(float2 p) {
    float v = 0.0f;
    float amp = 0.5f;
    [unroll] for (int i = 0; i < 4; ++i) {
        v += ValueNoise(p) * amp;
        p = p * 2.03f + float2(17.1f, 9.3f);
        amp *= 0.5f;
    }
    return v / 0.9375f;
}

/// @brief 六角形の網目（尖った頂点が上下に来る向き）
/// @param q    網目の座標（1 = セル 1 つの幅）
/// @param cell [out] セルの番号（セルごとの乱数に使う）
/// @return セルの中心からの距離（0: 中心 〜 0.5: 辺の上）
float HexDistance(float2 q, out float2 cell) {
    const float2 s = float2(1.0f, 1.7320508f);
    const float4 hc = floor(float4(q, q - float2(0.5f, 1.0f)) / s.xyxy) + 0.5f;
    const float4 h = float4(q - hc.xy * s, q - (hc.zw + 0.5f) * s);
    const bool first = dot(h.xy, h.xy) < dot(h.zw, h.zw);
    const float2 local = first ? h.xy : h.zw;
    cell = first ? hc.xy : hc.zw + 0.5f;
    const float2 a = abs(local);
    return max(dot(a, normalize(s)), a.x);
}

/// @brief 墨のバリアを重ねる
PixelShaderOutput main(VertexShaderOutput input) {
    PixelShaderOutput output;
    const float2 uv = input.texcoord;

    if (strength <= 0.001f) {
        output.color = gTexture.SampleLevel(gSamplerClamp, uv, 0.0f);
        return output;
    }

    float width, height;
    gTexture.GetDimensions(width, height);
    const float aspect = width / max(height, 1.0f);

    // 画面の高さを 1 とした、中央からの位置。rn は「画面の角 = 1」の距離
    const float2 p = (uv - 0.5f) * float2(aspect, 1.0f);
    const float halfDiag = 0.5f * length(float2(aspect, 1.0f));
    const float rn = length(p) / halfDiag;

    // 屈折：外周の景色をわずかに内側へ寄せる（膜越しに見ている感じ）
    const float2 uvRefract = 0.5f + (uv - 0.5f) * (1.0f - 0.03f * strength * rn * rn);
    const float4 src = gTexture.SampleLevel(gSamplerClamp, uvRefract, 0.0f);
    float3 col = src.rgb;

    // ---- 墨の濃淡（ドメインワープした fBm。水に溶いた墨のようにゆっくり渦を巻く） ----
    const float t = time * 0.12f;
    const float2 np = p * 2.6f;
    const float2 warp = float2(Fbm(np + float2(t, -t * 0.7f)), Fbm(np + float2(5.2f - t * 0.6f, 1.3f + t)));
    const float swirl = Fbm(np * 1.4f + warp * 1.8f);

    // 広がった範囲（張る瞬間は中央から外へ）。先頭の形も墨の濃淡で崩す
    const float frontWobbly = front + (swirl - 0.5f) * 0.18f;
    const float reveal = 1.0f - smoothstep(frontWobbly - 0.1f, frontWobbly, rn);
    const float frontRing = exp(-pow((rn - frontWobbly) / 0.06f, 2.0f)) * step(front, 1.3f);

    // 外周ほど膜が厚い
    const float fres = smoothstep(0.05f, 1.0f, rn);

    // 墨の膜：中央は薄く（照準が見える）、外周ほど濃く、濃淡でまだらにする
    float wash = lerp(0.14f, 0.42f, fres) * (0.55f + 0.9f * swirl);
    // 外周の滲み：墨が不規則に溜まって内側へ入り込む
    const float bleed = smoothstep(0.62f, 0.85f, rn * 0.75f + swirl * 0.45f);
    wash += bleed * 0.3f;
    wash = saturate(wash * reveal + frontRing * 0.35f) * strength;

    // 墨は少し青みがかった黒。墨の下では色が少し抜ける
    const float3 inkColor = float3(0.02f, 0.02f, 0.032f);
    const float luma = dot(col, float3(0.299f, 0.587f, 0.114f));
    col = lerp(col, float3(luma, luma, luma), wash * 0.45f);
    col = lerp(col, inkColor, wash);

    // ---- 六角形の網目（外周ほど大きく曲げてドームの内側に見せる） ----
    const float hexScale = 8.0f; // 画面の高さあたりのセルの数
    const float2 q = p * (1.0f + 0.45f * rn * rn) * hexScale;
    float2 cell;
    const float d = HexDistance(q, cell);
    const float px = fwidth(d) * 1.2f + 1e-4f;
    const float lineCore = 1.0f - smoothstep(0.0f, px * 1.6f, 0.5f - d);          // 墨の線
    const float lineSheen = 1.0f - smoothstep(px * 1.6f, px * 6.0f + 0.03f, 0.5f - d); // 線の脇の光沢

    // セルごとの明滅と、中央から外へゆっくり走る光沢の帯
    const float cellRand = Hash21(cell);
    const float pulse = 0.6f + 0.4f * sin(time * 2.2f + cellRand * 6.2831853f);
    const float scan = exp(-pow((rn - frac(time * 0.5f) * 1.5f) / 0.09f, 2.0f));

    // 中央（照準のまわり）は網目を消して見通せるようにする。線も墨の濃淡で途切れさせる
    const float center = smoothstep(0.08f, 0.32f, rn);
    const float inkBreak = smoothstep(0.25f, 0.55f, swirl + 0.15f);
    const float lineMask = center * reveal * inkBreak * strength;

    // 墨の線（暗く）
    col = lerp(col, inkColor, lineCore * lerp(0.25f, 0.6f, fres) * lineMask);
    // 線の脇の光沢（ごく薄い灰色。直前回避の間は金）
    const float3 sheenColor = lerp(float3(0.55f, 0.58f, 0.66f), float3(1.0f, 0.78f, 0.3f), saturate(just));
    const float sheen = lineSheen * (lerp(0.05f, 0.16f, fres) * pulse + scan * 0.18f + saturate(just) * 0.25f);
    col += sheenColor * sheen * lineMask;

    output.color = float4(col, src.a);
    return output;
}
