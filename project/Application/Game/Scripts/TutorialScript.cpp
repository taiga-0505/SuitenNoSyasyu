#include "ECS/ScriptableEntity.h"
#include "ECS/ScriptRegistry.h"
#include "Scene.h"
#include "RenderCommon.h"
#include "Engine/Render/RenderContext.h"
#include "Framework/App.h"
#include "Common/Log/Log.h"
#include "Game/Framework/GameInput.h"
#include "Game/Framework/PlayerHud.h"
#include "Game/Framework/PlayerMotionTracker.h"
#include "Game/Framework/UiLayout.h"

#if RC_ENABLE_IMGUI
#include "imgui/imgui.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

// =====================================================================
// チュートリアル（第 1 面に置く）
// =====================================================================
// 画面下に「いま覚える操作」を 1 つずつ、ボタンの札と短い言葉で出し、その操作ができたら次へ進む。
//
//   1〜4（撃つ・武器を持ち替える・墨隠れ・潜る）
//       出発地点でレールを止めて教える（敵はまだいない）。
//   5 八腕ロックオン … ウェーブ 1 の間に教える
//   6 弾き返し      … ウェーブ 2 の間に教える（タコの墨玉・鳥の羽根を撃ち落とす）
//   7 大墨          … ウェーブ 2 のあとでレールを止め、墨ゲージを満タンにして撃たせる
//   最後に一言出して、ウェーブ 3 は自由に戦わせる。
//
// 見せ方：
//   - 箱のパネルは使わず、滲んだ墨の帯の上に「ボタンの札＋短い言葉」を置く。補足は小さく 1 行だけ。
//   - 進み具合は帯の下の墨の点（済んだ分だけ塗る）で見せ、数字は出さない。
//   - 武器の持ち替えと大墨は、操作の結果が左下の HUD に出るので、まわりを暗くして
//     その HUD だけを照らし、跳ねる矢印と名札で指し示す（PlayerHud と同じ位置を使う）。
//
// ウェーブ中に教える手順（5・6）は、その操作をしないままウェーブが終わったら飛ばす
// （ウェーブの敵がいないと練習できないため）。
//
// ほかのスクリプトとはタグだけで話す（互いのヘッダを include しない）。
//   自機（カメラ）のタグ
//     stat_shots など      : RailShooterController が操作のたびに 1 足す回数。ここで「できたか」を見る
//     intro_playing        : 開始演出の間 1。終わるまで何も出さない
//     game_over            : 力尽きたら 1。以後は何も出さない
//     demo_rail_hold       : 1 の間 RailMovementScript が進まない。1〜4 と 7 で立てる
//     tutorial_fill_gauge  : 1 を立てると RailShooterController が墨ゲージを満タンにする（7 の直前）
//   WaveManager のタグ
//     wave_active          : 進行中のウェーブ id（Idle なら 0）
//     waves_cleared        : 累計クリア数
// =====================================================================

namespace {

/// @brief 手順を出してよい時機（ゲート）
enum class TutorialGate {
  HoldRail,    ///< レールを止めて、すぐ教える
  Wave1,       ///< ウェーブ 1 の間（終わったら飛ばす）
  Wave2,       ///< ウェーブ 2 の間（終わったら飛ばす）
  AfterWave2,  ///< ウェーブ 2 のあと、レールを止めて教える
};

/// @brief 手順を出している間に照らす HUD
enum class TutorialFocus {
  None,     ///< 照らさない
  Weapons,  ///< 左下の武器のマス（持ち替え）
  InkGauge, ///< 墨ゲージ（大墨）
};

/// @brief チュートリアルの手順 1 つ
/// @details 振る舞いの無い表のデータなので struct にしている。
struct TutorialStep {
  const char *verb;                  ///< ボタンの札の横に出す短い言葉（「撃つ」など）
  const char *hint;                  ///< 補足（小さく 1 行。無ければ空文字）
  std::vector<const char *> actions; ///< 札にする入力アクション（GameInput の名前。空なら札を出さない）
  TutorialGate gate;                 ///< 出してよい時機
  TutorialFocus focus;               ///< 照らす HUD
  const char *statKey;               ///< 自機のタグ名（この回数が増えたら「できた」）
  int need;                          ///< 何回やったら「できた」か（出した時点からの増分）
};

/// @brief チュートリアルの手順の一覧（並び順 = 教える順）
/// @return 手順の一覧
const std::vector<TutorialStep> &Steps() {
  static const std::vector<TutorialStep> kSteps = {
      {"撃つ", "押しっぱなしで連射", {GameInput::kFire}, TutorialGate::HoldRail, TutorialFocus::None,
       "stat_shots", 6},
      {"武器を持ち替える", "左下の印が、いま持っている武器", {GameInput::kWeaponPrev, GameInput::kWeaponNext},
       TutorialGate::HoldRail, TutorialFocus::Weapons, "stat_weapon_switch", 2},
      {"墨隠れ", "当たる寸前に張れば「見切り」。しばらく攻めが強まる", {GameInput::kInkCloak},
       TutorialGate::HoldRail, TutorialFocus::None, "stat_cloak", 1},
      {"潜る", "潜っているあいだは何も当たらない", {GameInput::kDive}, TutorialGate::HoldRail,
       TutorialFocus::None, "stat_dive", 1},
      {"押したまま敵をなぞり、離して撃つ", "八本の腕で、八体まで", {GameInput::kLockOn}, TutorialGate::Wave1,
       TutorialFocus::None, "stat_lock_volley", 1},
      {"飛んでくる弾を撃ち落とす", "撃ち落とした弾は、撃ってきた敵へ返っていく", {}, TutorialGate::Wave2,
       TutorialFocus::None, "stat_deflect", 1},
      {"大墨", "墨ゲージが満ちたら撃てる。敵の弾ごと呑み込む", {GameInput::kInkBomb},
       TutorialGate::AfterWave2, TutorialFocus::InkGauge, "stat_bomb", 1},
  };
  return kSteps;
}

/// @brief アクションの割り当てのうち、キーボード・マウス（またはパッド）の最初の 1 つを札の文字にする
/// @param action        入力アクション名
/// @param keyboardMouse true ならキーボード・マウス側、false ならパッド側
/// @return 札の文字（割り当てが無ければ空文字）
std::string FirstBinding(const char *action, bool keyboardMouse) {
  for (const auto &b : GameInput::Actions().GetBindings(action)) {
    if (GameInput::IsKeyboardMouse(b) == keyboardMouse) return GameInput::DisplayName(b);
  }
  return {};
}

} // namespace

/// @brief 第 1 面のチュートリアル。画面下に操作を 1 つずつ出し、できたら次へ進む
class TutorialScript : public Chaso::ScriptableEntity {
public:
  /// @brief 調整値を JSON へ書き出す
  nlohmann::json Serialize() override {
    return {{"fontPath", fontPath_}, {"enabled", enabled_}};
  }

  /// @brief JSON から調整値を読み込む（無いキーは今の値のまま）
  void Deserialize(const nlohmann::json &j) override {
    if (j.contains("fontPath") && j["fontPath"].is_string()) fontPath_ = j["fontPath"].get<std::string>();
    if (j.contains("enabled") && j["enabled"].is_boolean()) enabled_ = j["enabled"].get<bool>();
  }

protected:
  /// @brief 文字のフォントを読み込む（PauseMenu と同じく基準サイズ × 実解像度の倍率）
  void OnCreate() override {
    float w = kDesignW, h = kDesignH;
    UiLayout::GetScreenSize(w, h);
    fontScale_ = (std::max)(0.01f, (std::min)(w / kDesignW, h / kDesignH));
    verbFont_ = Chaso::LoadFont(fontPath_, std::round(kVerbPx * fontScale_), 1024);
    smallFont_ = Chaso::LoadFont(fontPath_, std::round(kSmallPx * fontScale_), 1024);
    index_ = 0;
    phase_ = Phase::Waiting;
  }

  /// @brief 今の手順を進める（出す時機を待つ → 出す → できたら札を押した演出を出して次へ）
  /// @param deltaTime 経過秒数（0 のフレームはポーズ中なので何もしない）
  void OnUpdate(float deltaTime) override {
    if (deltaTime <= 0.0f) return;
    time_ += deltaTime;
    Chaso::Scene *scene = GetScene();
    if (!scene) return;
    std::shared_ptr<Chaso::Entity> cam = PlayerMotionTracker::FindPlayerCamera(scene);
    if (!cam) return;

    // 持ち替えたら、その武器の印を弾けさせる（武器の手順で HUD を照らしているときに見える）
    const int weapon = cam->GetTagInt("hud_weapon_index", 0);
    if (weaponIndex_ >= 0 && weapon != weaponIndex_) weaponFlash_ = kWeaponFlashDuration;
    weaponIndex_ = weapon;
    if (weaponFlash_ > 0.0f) weaponFlash_ -= deltaTime;

    // 無効・力尽きた・全部終わった：レールを止めていたら放して終わる
    if (!enabled_ || cam->GetTagInt("game_over", 0) == 1 || index_ >= static_cast<int>(Steps().size())) {
      SetRailHold(*cam, false);
      if (finishTimer_ > 0.0f) finishTimer_ -= deltaTime;
      return;
    }
    // 開始演出（深海からの浮上）の間は待つ。終わってから少し間を置いて出す
    if (cam->GetTagInt("intro_playing", 0) == 1) {
      introDelay_ = 0.8f;
      return;
    }
    if (introDelay_ > 0.0f) {
      introDelay_ -= deltaTime;
      return;
    }

    Chaso::Entity *waves = scene->FindEntityByName("WaveManager");
    const int waveActive = waves ? waves->GetTagInt("wave_active", 0) : 0;
    const int wavesCleared = waves ? waves->GetTagInt("waves_cleared", 0) : 0;
    const TutorialStep &step = Steps()[static_cast<size_t>(index_)];
    const bool waveOver = (step.gate == TutorialGate::Wave1 && wavesCleared >= 1) ||
                          (step.gate == TutorialGate::Wave2 && wavesCleared >= 2);
    shownTime_ += deltaTime;

    switch (phase_) {
    case Phase::Waiting: {
      // ウェーブ中に教える手順は、そのウェーブが終わっていたら飛ばす
      if (waveOver) {
        Advance();
        break;
      }
      bool open = false;
      switch (step.gate) {
      case TutorialGate::HoldRail: open = true; break;
      case TutorialGate::Wave1: open = (waveActive == 1); break;
      case TutorialGate::Wave2: open = (waveActive == 2); break;
      case TutorialGate::AfterWave2: open = (wavesCleared >= 2); break;
      }
      if (!open) break;
      // 出す：この時点の回数を基準にする（前にやった分は数えない）
      baseline_ = cam->GetTagInt(step.statKey, 0);
      phase_ = Phase::Showing;
      shownTime_ = 0.0f;
      if (step.gate == TutorialGate::AfterWave2) cam->SetTag("tutorial_fill_gauge", 1); // 大墨を撃てるようにする
      Chaso::Log::Print(std::string("[Tutorial] step ") + std::to_string(index_ + 1) + ": " + step.verb);
      break;
    }
    case Phase::Showing:
      progress_ = cam->GetTagInt(step.statKey, 0) - baseline_;
      // HUD を照らす手順は、照らした場所を見てもらえるよう kFocusMinTime 秒は終えない
      // （ホイールを一度回すだけで 2 回ぶん切り替わり、暗くなりきる前に終わってしまうため）
      if (progress_ >= step.need && (step.focus == TutorialFocus::None || shownTime_ >= kFocusMinTime)) {
        phase_ = Phase::Done;
        doneTimer_ = kDoneDuration;
      } else if (waveOver) {
        Advance(); // やらないままウェーブが終わった
      }
      break;
    case Phase::Done:
      doneTimer_ -= deltaTime;
      if (doneTimer_ <= 0.0f) Advance();
      break;
    }

    // レールを止める手順を出している（または済んだ演出を出している）間は止める
    bool hold = false;
    if (phase_ != Phase::Waiting && index_ < static_cast<int>(Steps().size())) {
      const TutorialGate g = Steps()[static_cast<size_t>(index_)].gate;
      hold = (g == TutorialGate::HoldRail || g == TutorialGate::AfterWave2);
    }
    SetRailHold(*cam, hold);
  }

  /// @brief 操作の札・HUD の照らし・進み具合を描く（ポストプロセスの後。水中の歪みが乗らない）
  void OnOverlayRender() override {
    if (!enabled_) return;
    Chaso::Scene *scene = GetScene();
    if (!scene) return;
    std::shared_ptr<Chaso::Entity> cam = PlayerMotionTracker::FindPlayerCamera(scene);
    if (!cam || cam->GetTagInt("intro_playing", 0) == 1 || cam->GetTagInt("game_over", 0) == 1) return;
    if (cam->GetTagInt("clear_chart_playing", 0) == 1) return;
    // ポーズメニュー（ESC）を開いている間は出さない（メニューの上に重なるため）
    if (const Chaso::SceneContext *ctx = GetSceneContext(); ctx && ctx->gamePaused) return;
    UpdateLayout();

    const int count = static_cast<int>(Steps().size());
    if (index_ >= count) {
      // 全部終わった：一言だけ出して消える
      if (finishTimer_ <= 0.0f) return;
      const float a = (std::min)(1.0f, finishTimer_ / 0.6f) * (std::min)(1.0f, (4.0f - finishTimer_) / 0.3f);
      const std::string msg = "ここから先は、実戦";
      const float w = TextWidth(verbFont_, msg);
      DrawInkBand(kDesignW * 0.5f, kRowY + 16.0f, w + 120.0f, 64.0f, a);
      DrawText(verbFont_, msg, kDesignW * 0.5f, kRowY, {0.96f, 0.93f, 0.86f, a}, Chaso::TextAlign::Center);
      DrawDots(kRowY + 50.0f, count, a);
      return;
    }
    if (phase_ == Phase::Waiting) return;

    const TutorialStep &step = Steps()[static_cast<size_t>(index_)];
    // 出た直後は下から浮かび上がり、済んだら薄れながら上へ抜ける
    const float appear = Smooth((std::min)(1.0f, shownTime_ / 0.3f));
    float fade = 1.0f;
    float lift = (1.0f - appear) * 14.0f;
    if (phase_ == Phase::Done) {
      const float k = 1.0f - (std::max)(0.0f, doneTimer_) / kDoneDuration; // 0 → 1
      fade = 1.0f - Smooth((std::max)(0.0f, (k - 0.45f) / 0.55f));
      lift -= Smooth(k) * 10.0f;
    }
    const float a = appear * fade;

    // 1 行目：［札］［札］ 言葉
    const float y = kRowY + lift;
    std::vector<std::string> caps;
    for (const char *action : step.actions) {
      const std::string kb = FirstBinding(action, true);
      if (!kb.empty()) caps.push_back(kb);
    }
    std::vector<std::string> padCaps;
    for (const char *action : step.actions) {
      const std::string pad = FirstBinding(action, false);
      if (!pad.empty()) padCaps.push_back(pad);
    }
    float rowW = TextWidth(verbFont_, step.verb);
    for (const auto &c : caps) rowW += CapWidth(c) + kCapGap;
    if (!caps.empty()) rowW += 10.0f;
    const std::string hint = step.hint;
    const float hintW = hint.empty() ? 0.0f : TextWidth(smallFont_, hint);
    std::string padText;
    for (const auto &p : padCaps) padText += (padText.empty() ? "" : " ") + p;
    const float bandW = (std::max)(rowW, hintW) + 140.0f;

    // 照らす HUD（札より先に描く。暗くした上に札が乗る）。札の帯の左端から HUD へ導線を引く
    if (step.focus != TutorialFocus::None) DrawFocus(step.focus, a, kDesignW * 0.5f - bandW * 0.5f, y + 30.0f);

    DrawInkBand(kDesignW * 0.5f, y + 30.0f, bandW, hint.empty() ? 70.0f : 96.0f, a);

    // 済んだ瞬間は札が押し込まれる（少し縮んで明るくなる）
    float press = 0.0f;
    if (phase_ == Phase::Done) {
      const float k = 1.0f - (std::max)(0.0f, doneTimer_) / kDoneDuration;
      press = (k < 0.25f) ? std::sin(k / 0.25f * 3.1415926f) : 0.0f;
    }
    float x = kDesignW * 0.5f - rowW * 0.5f;
    for (const auto &c : caps) {
      DrawKeyCap(c, x, y + 4.0f, a, press);
      x += CapWidth(c) + kCapGap;
    }
    if (!caps.empty()) x += 10.0f;
    DrawText(verbFont_, step.verb, x, y, {0.96f, 0.93f, 0.86f, a}, Chaso::TextAlign::Left);

    // パッドの割り当ては、札の列の右下に小さく
    if (!padText.empty()) {
      DrawText(smallFont_, padText, kDesignW * 0.5f + rowW * 0.5f + 14.0f, y + 12.0f, {0.7f, 0.74f, 0.8f, 0.7f * a},
               Chaso::TextAlign::Left);
    }
    // 2 行目：補足
    if (!hint.empty()) {
      DrawText(smallFont_, hint, kDesignW * 0.5f, y + 44.0f, {0.82f, 0.85f, 0.9f, 0.85f * a}, Chaso::TextAlign::Center);
    }
    // 回数が要る手順は、言葉の右肩に残り回数を細かく
    if (step.need > 1 && phase_ == Phase::Showing) {
      char buf[16];
      std::snprintf(buf, sizeof(buf), "%d/%d", (std::min)((std::max)(progress_, 0), step.need), step.need);
      DrawText(smallFont_, buf, kDesignW * 0.5f + rowW * 0.5f + 14.0f, y - 8.0f, {0.95f, 0.85f, 0.55f, 0.8f * a},
               Chaso::TextAlign::Left);
    }
    // 進み具合（墨の点）
    DrawDots(y + (hint.empty() ? 56.0f : 80.0f), count, a);
  }

  /// @brief レールの止めを外し、フォントを解放する
  void OnDestroy() override {
    if (Chaso::Scene *scene = GetScene()) {
      if (std::shared_ptr<Chaso::Entity> cam = PlayerMotionTracker::FindPlayerCamera(scene)) SetRailHold(*cam, false);
    }
    if (verbFont_ >= 0) { Chaso::UnloadFont(verbFont_); verbFont_ = -1; }
    if (smallFont_ >= 0) { Chaso::UnloadFont(smallFont_); smallFont_ = -1; }
  }

public:
  /// @brief 今の手順と、手順を飛ばす・最初からやり直すボタンを Inspector に出す
  void OnImGui() override {
#if RC_ENABLE_IMGUI
    ImGui::Checkbox("Enabled", &enabled_);
    const int n = static_cast<int>(Steps().size());
    ImGui::Text("Step %d / %d  (%s)", (std::min)(index_ + 1, n), n,
                index_ < n ? Steps()[static_cast<size_t>(index_)].verb : "finished");
    ImGui::Text("Phase: %s", phase_ == Phase::Waiting ? "Waiting" : (phase_ == Phase::Showing ? "Showing" : "Done"));
    if (ImGui::Button("Skip Step")) Advance();
    ImGui::SameLine();
    if (ImGui::Button("Restart")) {
      index_ = 0;
      phase_ = Phase::Waiting;
    }
#endif
  }

private:
  /// @brief 今の手順の進み具合
  enum class Phase {
    Waiting, ///< 出す時機を待っている
    Showing, ///< 出していて、操作を待っている
    Done,    ///< できた（札を押した演出を出している）
  };

  // 1280x720 基準の配置
  static constexpr float kDesignW = 1280.0f;
  static constexpr float kDesignH = 720.0f;
  static constexpr float kVerbPx = 30.0f;     ///< 言葉の文字サイズ
  static constexpr float kSmallPx = 19.0f;    ///< 補足・札・パッドの文字サイズ
  static constexpr float kRowY = 498.0f;      ///< 1 行目の上端（照準の下、HUD の上）
  static constexpr float kCapH = 34.0f;       ///< 札の高さ
  static constexpr float kCapPadX = 12.0f;    ///< 札の左右の余白
  static constexpr float kCapGap = 8.0f;      ///< 札どうしの間
  static constexpr float kDoneDuration = 0.8f; ///< 済んだ演出の長さ（秒）
  static constexpr float kFocusMinTime = 2.0f; ///< HUD を照らす手順を出しておく最短の時間（秒）

  static float Smooth(float x) {
    x = (std::max)(0.0f, (std::min)(1.0f, x));
    return x * x * (3.0f - 2.0f * x);
  }

  /// @brief 次の手順へ進む（全部終わったら締めの一言を出す）
  void Advance() {
    ++index_;
    phase_ = Phase::Waiting;
    shownTime_ = 0.0f;
    progress_ = 0;
    if (index_ >= static_cast<int>(Steps().size())) {
      finishTimer_ = 4.0f;
      Chaso::Log::Print("[Tutorial] finished");
    }
  }

  /// @brief レールを止める・放す（自分が立てたときだけ外す）
  void SetRailHold(Chaso::Entity &cam, bool hold) {
    if (hold == holdingRail_) return;
    holdingRail_ = hold;
    cam.SetTag("demo_rail_hold", hold ? 1 : 0);
  }

  /// @brief 今の画面サイズから 1280x720 基準のレターボックス配置を求める
  void UpdateLayout() {
    screenW_ = kDesignW;
    screenH_ = kDesignH;
    UiLayout::GetScreenSize(screenW_, screenH_);
    s_ = (std::max)(0.01f, (std::min)(screenW_ / kDesignW, screenH_ / kDesignH));
    ox_ = (screenW_ - kDesignW * s_) * 0.5f;
    oy_ = (screenH_ - kDesignH * s_) * 0.5f;
  }

  /// @brief 基準座標 → 画面のピクセル
  Chaso::Vector2 ToPx(float x, float y) const { return {ox_ + x * s_, oy_ + y * s_}; }

  /// @brief 文字の描画倍率（ロード時のスケールとの比）
  float FontScale() const { return (fontScale_ > 0.0f) ? s_ / fontScale_ : 1.0f; }

  /// @brief 文字列の幅（基準座標）
  float TextWidth(int font, const std::string &text) const {
    if (font < 0 || text.empty()) return 0.0f;
    return Chaso::MeasureString(font, text, FontScale()).x / s_;
  }

  /// @brief 札の幅（基準座標）
  float CapWidth(const std::string &label) const { return TextWidth(smallFont_, label) + kCapPadX * 2.0f; }

  /// @brief 基準座標で文字を描く（薄い影付き）
  void DrawText(int font, const std::string &text, float x, float y, const Chaso::Vector4 &color, Chaso::TextAlign align,
                float scale = 1.0f) const {
    if (font < 0 || text.empty() || color.w <= 0.001f) return;
    const float fs = FontScale() * scale;
    const Chaso::Vector2 p = ToPx(x, y);
    const float sh = 2.0f * s_;
    Chaso::DrawString(font, text, {p.x + sh, p.y + sh}, {0.0f, 0.0f, 0.02f, 0.55f * color.w}, fs, align);
    Chaso::DrawString(font, text, p, color, fs, align);
  }

  /// @brief 文字の後ろに敷く、滲んだ墨の帯（縁を大きくぼかした暗い帯を 2 枚重ねる）
  /// @param cx 中心 X（基準座標）
  /// @param cy 中心 Y（基準座標）
  /// @param w  幅
  /// @param h  高さ
  /// @param alpha 不透明度
  void DrawInkBand(float cx, float cy, float w, float h, float alpha) const {
    if (alpha <= 0.001f) return;
    // 外側：大きくぼかした薄い墨。内側：少し濃い芯。端がゆっくり揺れて、筆で掃いた跡のように見せる
    const float sway = std::sin(time_ * 1.3f) * 6.0f;
    const Chaso::Vector2 a0 = ToPx(cx - w * 0.5f - 20.0f + sway, cy - h * 0.5f);
    const Chaso::Vector2 a1 = ToPx(cx + w * 0.5f + 20.0f - sway, cy + h * 0.5f);
    Chaso::DrawBox(a0, a1, {0.01f, 0.015f, 0.03f, 0.42f * alpha}, Chaso::kFill, 34.0f * s_);
    const Chaso::Vector2 b0 = ToPx(cx - w * 0.4f, cy - h * 0.32f);
    const Chaso::Vector2 b1 = ToPx(cx + w * 0.4f, cy + h * 0.32f);
    Chaso::DrawBox(b0, b1, {0.01f, 0.012f, 0.025f, 0.38f * alpha}, Chaso::kFill, 22.0f * s_);
  }

  /// @brief ボタンの札（紙のような明るい札に、濃い文字）
  /// @param label 札の文字
  /// @param x     左端（基準座標）
  /// @param y     上端（基準座標）
  /// @param alpha 不透明度
  /// @param press 押し込み（0〜1。札が少し沈んで明るくなる）
  void DrawKeyCap(const std::string &label, float x, float y, float alpha, float press) const {
    const float w = CapWidth(label);
    const float sink = 3.0f * press;
    // 札の下の影（押し込むと影が詰まる）
    Chaso::DrawBox(ToPx(x, y + kCapH - 2.0f), ToPx(x + w, y + kCapH + 3.0f - sink), {0.0f, 0.0f, 0.0f, 0.45f * alpha},
                Chaso::kFill, 2.0f * s_);
    const float bright = 0.88f + 0.12f * press;
    Chaso::DrawBox(ToPx(x, y + sink), ToPx(x + w, y + kCapH), {bright, bright * 0.97f, bright * 0.9f, 0.95f * alpha},
                Chaso::kFill, 1.5f * s_);
    const float lineH = (smallFont_ >= 0) ? Chaso::GetFontLineHeight(smallFont_, FontScale()) / s_ : kSmallPx;
    const Chaso::Vector2 p = ToPx(x + w * 0.5f, y + sink + (kCapH - sink - lineH) * 0.5f);
    Chaso::DrawString(smallFont_, label, p, {0.08f, 0.08f, 0.12f, alpha}, FontScale(), Chaso::TextAlign::Center);
  }

  /// @brief 進み具合の墨の点（済んだ手順は塗り、今の手順は輪だけで脈打つ）
  /// @param y     点の中心の高さ（基準座標）
  /// @param count 手順の数
  /// @param alpha 不透明度
  void DrawDots(float y, int count, float alpha) const {
    const float gap = 16.0f;
    const float x0 = kDesignW * 0.5f - gap * static_cast<float>(count - 1) * 0.5f;
    for (int i = 0; i < count; ++i) {
      const Chaso::Vector2 c = ToPx(x0 + gap * static_cast<float>(i), y);
      const bool done = (i < index_) || (i == index_ && phase_ == Phase::Done);
      if (done) {
        Chaso::DrawCircle(c, 4.0f * s_, {0.95f, 0.9f, 0.8f, 0.9f * alpha}, Chaso::kFill, 1.0f);
      } else if (i == index_) {
        const float pulse = 0.5f + 0.5f * std::sin(time_ * 5.0f);
        Chaso::DrawCircle(c, (4.0f + pulse) * s_, {0.95f, 0.9f, 0.8f, 0.8f * alpha}, Chaso::kWire, 1.0f);
      } else {
        Chaso::DrawCircle(c, 3.0f * s_, {0.95f, 0.9f, 0.8f, 0.3f * alpha}, Chaso::kFill, 1.0f);
      }
    }
  }

  /// @brief HUD を照らす：まわりを暗くし、その HUD を囲む枠・上から跳ねる矢印・名札・札からの導線を出す
  /// @param focus   照らす HUD
  /// @param alpha   不透明度
  /// @param fromX   導線の出どころ（札の帯の左端。基準座標）
  /// @param fromY   同じく高さ
  /// @details 武器のときは、いま持っている武器の印を光らせ、持ち替えた瞬間はその印を弾けさせる
  ///          （操作の結果がそこに出ることを見せる）。
  void DrawFocus(TutorialFocus focus, float alpha, float fromX, float fromY) const {
    if (alpha <= 0.001f) return;
    PlayerHud::Rect r{};
    const char *label = "";
    if (focus == TutorialFocus::Weapons) {
      r = PlayerHud::WeaponSlots(kWeaponCount, screenH_);
      label = "武器";
    } else if (focus == TutorialFocus::InkGauge) {
      r = PlayerHud::InkGauge(screenH_);
      label = "墨ゲージ";
    } else {
      return;
    }
    const Chaso::Vector4 cream = {1.0f, 0.95f, 0.82f, 1.0f};
    const float pad = 8.0f * s_;
    const Chaso::Vector2 c = {r.CenterX(), r.CenterY()};
    const float halfW = (r.x1 - r.x0) * 0.5f + pad;
    const float halfH = (r.y1 - r.y0) * 0.5f + pad;
    const float hole = std::sqrt(halfW * halfW + halfH * halfH) + 4.0f * s_;

    // まわりをしっかり暗くする：照らす場所（穴）の上・下・左・右を 4 枚の四角で覆う
    {
      const Chaso::Vector4 dim = {0.0f, 0.0f, 0.02f, 0.68f * alpha};
      const float hx0 = (std::max)(0.0f, c.x - hole), hx1 = (std::min)(screenW_, c.x + hole);
      const float hy0 = (std::max)(0.0f, c.y - hole * 0.7f), hy1 = (std::min)(screenH_, c.y + hole * 0.7f);
      Chaso::DrawBox({0.0f, 0.0f}, {screenW_, hy0}, dim, Chaso::kFill, 1.0f);       // 上
      Chaso::DrawBox({0.0f, hy1}, {screenW_, screenH_}, dim, Chaso::kFill, 1.0f);   // 下
      Chaso::DrawBox({0.0f, hy0}, {hx0, hy1}, dim, Chaso::kFill, 1.0f);             // 左
      Chaso::DrawBox({hx1, hy0}, {screenW_, hy1}, dim, Chaso::kFill, 1.0f);         // 右
    }

    // 札の帯から HUD へ、流れる点線の導線（目を左下へ運ぶ）
    {
      const Chaso::Vector2 p0 = ToPx(fromX, fromY);
      const Chaso::Vector2 p1 = {c.x + halfW * 0.4f, r.y0 - pad - 34.0f * s_};
      const float dx = p1.x - p0.x, dy = p1.y - p0.y;
      const float len = std::sqrt(dx * dx + dy * dy);
      if (len > 1.0f) {
        const float dash = 14.0f * s_, gap = 10.0f * s_;
        const float period = dash + gap;
        const float shift = std::fmod(time_ * 60.0f * s_, period); // 札から HUD へ流れる
        for (float t = -period + shift; t < len; t += period) {
          const float t0 = (std::max)(0.0f, t), t1 = (std::min)(len, t + dash);
          if (t1 <= t0) continue;
          Chaso::DrawLine({p0.x + dx * t0 / len, p0.y + dy * t0 / len}, {p0.x + dx * t1 / len, p0.y + dy * t1 / len},
                       {cream.x, cream.y, cream.z, 0.75f * alpha}, 2.5f * s_, 1.0f);
        }
      }
    }

    // 囲む枠（脈打つ）。外側に柔らかい光を重ねる
    const float pulse = 0.5f + 0.5f * std::sin(time_ * 5.0f);
    const float grow = pulse * 4.0f * s_;
    Chaso::DrawBox({r.x0 - pad - grow - 6.0f * s_, r.y0 - pad - grow - 6.0f * s_},
                {r.x1 + pad + grow + 6.0f * s_, r.y1 + pad + grow + 6.0f * s_},
                {cream.x, cream.y, cream.z, 0.18f * alpha}, Chaso::kFill, 14.0f * s_);
    Chaso::DrawBox({r.x0 - pad - grow, r.y0 - pad - grow}, {r.x1 + pad + grow, r.y1 + pad + grow},
                {cream.x, cream.y, cream.z, (0.6f + 0.4f * pulse) * alpha}, Chaso::kWire, 1.5f);

    // 武器：いま持っている印を光らせ、持ち替えた瞬間は弾けさせる
    if (focus == TutorialFocus::Weapons && weaponIndex_ >= 0 && weaponIndex_ < kWeaponCount) {
      const PlayerHud::Rect slot = PlayerHud::WeaponSlot(weaponIndex_, screenH_);
      const float flash = (std::max)(0.0f, weaponFlash_) / kWeaponFlashDuration; // 1 → 0
      const float burst = (1.0f - flash) * 14.0f * s_;
      Chaso::DrawBox({slot.x0 - 3.0f * s_, slot.y0 - 3.0f * s_}, {slot.x1 + 3.0f * s_, slot.y1 + 3.0f * s_},
                  {cream.x, cream.y, cream.z, alpha}, Chaso::kWire, 1.5f);
      if (flash > 0.0f) {
        Chaso::DrawBox({slot.x0 - 3.0f * s_ - burst, slot.y0 - 3.0f * s_ - burst},
                    {slot.x1 + 3.0f * s_ + burst, slot.y1 + 3.0f * s_ + burst},
                    {cream.x, cream.y, cream.z, flash * alpha}, Chaso::kWire, 2.0f);
        Chaso::DrawBox({slot.x0, slot.y0}, {slot.x1, slot.y1}, {1.0f, 1.0f, 1.0f, 0.5f * flash * alpha});
      }
    }

    // 上から跳ねる矢印
    const float bounce = std::abs(std::sin(time_ * 4.5f)) * 10.0f * s_;
    const float tipY = r.y0 - pad - 10.0f * s_ - bounce;
    const float aw = 14.0f * s_;
    const float ah = 16.0f * s_;
    Chaso::DrawTriangle({c.x - aw, tipY - ah}, {c.x + aw, tipY - ah}, {c.x, tipY}, {cream.x, cream.y, cream.z, alpha},
                     Chaso::kFill, 1.0f);

    // 名札（矢印の上）
    const float lx = (c.x - ox_) / s_;
    const float ly = (tipY - ah - oy_) / s_ - 28.0f;
    DrawText(smallFont_, label, lx, ly, {cream.x, cream.y, cream.z, alpha}, Chaso::TextAlign::Center);
  }

  static constexpr int kWeaponCount = 3; ///< 武器の数（RailShooterController の WeaponSelector と同じ）
  static constexpr float kWeaponFlashDuration = 0.4f; ///< 持ち替えた印が弾ける長さ（秒）
  int weaponIndex_ = -1;       ///< いま持っている武器の番号（自機の hud_weapon_index タグ）
  float weaponFlash_ = 0.0f;   ///< 持ち替えた印が弾ける残り時間

  std::string fontPath_ = "Resources/fonts/Kiwi_Maru/KiwiMaru-Medium.ttf";
  bool enabled_ = true;        ///< false にするとチュートリアルを出さない（レールも止めない）
  int verbFont_ = -1;
  int smallFont_ = -1;
  float fontScale_ = 1.0f;     ///< フォントをロードした時点の 実解像度 / 基準解像度
  float s_ = 1.0f, ox_ = 0.0f, oy_ = 0.0f; ///< 描くときのレターボックス配置
  float screenW_ = kDesignW, screenH_ = kDesignH; ///< 画面の大きさ（ピクセル）

  int index_ = 0;              ///< 今の手順（Steps() の番号）
  Phase phase_ = Phase::Waiting;
  int baseline_ = 0;           ///< 手順を出した時点の回数（ここからの増分で「できた」を見る）
  int progress_ = 0;           ///< 今の手順で何回やったか
  float doneTimer_ = 0.0f;     ///< 済んだ演出の残り時間
  float shownTime_ = 0.0f;     ///< 今の手順を出してからの秒数（出る演出用）
  float introDelay_ = 0.0f;    ///< 開始演出のあとの間
  float finishTimer_ = 0.0f;   ///< 締めの一言の残り時間
  float time_ = 0.0f;          ///< 揺れ・脈打ちに使う経過時間
  bool holdingRail_ = false;   ///< 自分がレールを止めているか
};

REGISTER_SCRIPT(TutorialScript)
