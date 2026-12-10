#include "Sound.h"
#include "Common/ResourcePath.h"
#include "Common/Log/Log.h"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <mmreg.h> // WAVE_FORMAT_EXTENSIBLE / WAVE_FORMAT_IEEE_FLOAT / WAVEFORMATEXTENSIBLE
#include <mutex>
#include <string>
#include <vector>

// ==== Media Foundation ====
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace Chaso {
// =========================
// ユーティリティ
// =========================
bool SoundHasExt(const char *path, const char *ext) {
  if (!path || !ext)
    return false;
  std::string s(path);
  std::string e(ext);
  std::transform(s.begin(), s.end(), s.begin(), ::tolower);
  std::transform(e.begin(), e.end(), e.begin(), ::tolower);
  if (e.size() && e[0] != '.')
    e = "." + e;
  if (s.size() < e.size())
    return false;
  return s.rfind(e) == s.size() - e.size();
}

bool SoundIsMediaFoundationFormat(const char *path) {
  return SoundHasExt(path, ".mp3") || SoundHasExt(path, ".m4a") || SoundHasExt(path, ".aac") ||
         SoundHasExt(path, ".wma");
}

/// @details UTF-8 の文字列（ソース中のリテラルは /utf-8 でビルドしているため UTF-8）。
///          UTF-8 として不正なら ANSI コードページ（Content Browser 経由の
///          std::filesystem::path::string() など）とみなして変換する
std::wstring SoundPathToWide(const char *path) {
  if (!path)
    return L"";
  int lenW = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, nullptr, 0);
  if (lenW <= 0) {
    // UTF-8 ではない → OS のナロー文字列（ANSI）として扱う
    return std::filesystem::path(path).wstring();
  }
  std::wstring w(lenW, L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, &w[0], lenW);
  if (!w.empty() && w.back() == L'\0')
    w.pop_back();
  return w;
}

std::string SoundResolvePath(const char *filename) {
  if (!filename || !*filename) {
    return {};
  }
  return Chaso::ResolvePath(filename);
}

// =========================
// WAV ヘッダ解析
// =========================
/// @details "fmt " と "data" 以外のチャンク（LIST / JUNK / fact など）はすべて読み飛ばす。
///          ヘッダに書かれたサイズを信用せず、実ファイルサイズで上限を切る（壊れたヘッダで巨大確保しない）。
bool SoundParseWaveHeader(std::istream &file, int64_t fileSize, WAVEFORMATEX &outFmt, int64_t &dataOffset,
                          uint64_t &dataSize, const std::string &name) {
  if (fileSize < static_cast<int64_t>(sizeof(RiffHeader))) {
    Log::Print("[Sound] File too small: " + name);
    return false;
  }

  RiffHeader riff{};
  file.read(reinterpret_cast<char *>(&riff), sizeof(riff));
  if (!file || strncmp(riff.chunk.id, "RIFF", 4) != 0 || strncmp(riff.type, "WAVE", 4) != 0) {
    Log::Print("[Sound] Not a RIFF/WAVE file: " + name);
    return false;
  }

  WAVEFORMATEX fmt{};
  bool hasFmt = false;
  bool hasData = false;

  // チャンクを順に読み、fmt と data を拾う。他は読み飛ばす
  for (;;) {
    ChunkHeader chunk{};
    file.read(reinterpret_cast<char *>(&chunk), sizeof(chunk));
    if (!file) {
      break; // ファイル末尾に達した
    }
    if (chunk.size < 0) {
      break; // 壊れたヘッダ
    }
    // RIFF のチャンクは 2 バイト境界に揃えられる（奇数サイズなら 1 バイトのパディング）
    const std::streamoff padded = static_cast<std::streamoff>(chunk.size) + (chunk.size & 1);

    if (strncmp(chunk.id, "fmt ", 4) == 0) {
      // WAVEFORMATEXTENSIBLE(40byte) まで受け取れるようにバッファで読む
      BYTE raw[64] = {};
      const std::streamsize toRead =
          (std::min)(static_cast<std::streamsize>(chunk.size), static_cast<std::streamsize>(sizeof(raw)));
      file.read(reinterpret_cast<char *>(raw), toRead);
      if (!file) {
        break;
      }
      if (toRead < static_cast<std::streamsize>(offsetof(WAVEFORMATEX, cbSize))) {
        Log::Print("[Sound] fmt chunk too small: " + name);
        return false;
      }
      memcpy(&fmt, raw, (std::min)(static_cast<size_t>(toRead), sizeof(WAVEFORMATEX)));

      if (fmt.wFormatTag == WAVE_FORMAT_EXTENSIBLE && toRead >= 40) {
        // SubFormat の先頭 DWORD が 1=PCM / 3=IEEE float。基本形式に読み替える
        // （SoundData は WAVEFORMATEX しか持たないため）
        uint32_t subFormat = 0;
        memcpy(&subFormat, raw + 24, sizeof(subFormat));
        if (subFormat == WAVE_FORMAT_PCM || subFormat == WAVE_FORMAT_IEEE_FLOAT) {
          fmt.wFormatTag = static_cast<WORD>(subFormat);
        } else {
          Log::Print("[Sound] Unsupported WAVE_FORMAT_EXTENSIBLE subformat: " + name);
          return false;
        }
      }
      if (fmt.wFormatTag != WAVE_FORMAT_PCM && fmt.wFormatTag != WAVE_FORMAT_IEEE_FLOAT) {
        Log::Print("[Sound] Unsupported WAV format tag (" + std::to_string(fmt.wFormatTag) + "): " + name);
        return false;
      }
      fmt.cbSize = 0;
      hasFmt = true;
      file.seekg(padded - toRead, std::ios_base::cur);
    } else if (strncmp(chunk.id, "data", 4) == 0) {
      if (chunk.size <= 0) {
        Log::Print("[Sound] Empty data chunk: " + name);
        return false;
      }
      // 残りバイト数を超える宣言サイズは切り詰める
      const int64_t pos = static_cast<int64_t>(file.tellg());
      const int64_t remain = fileSize - pos;
      if (pos < 0 || remain <= 0) {
        Log::Print("[Sound] data chunk has no payload: " + name);
        return false;
      }
      dataOffset = pos;
      dataSize = static_cast<uint64_t>((std::min)(static_cast<int64_t>(chunk.size), remain));
      hasData = true;
      break; // data はストリーム末尾にあるのが通例。以降は読まない
    } else {
      file.seekg(padded, std::ios_base::cur);
    }
  }

  if (!hasFmt || !hasData || dataSize == 0) {
    Log::Print("[Sound] Missing fmt/data chunk: " + name);
    return false;
  }
  if (fmt.nChannels == 0 || fmt.nSamplesPerSec == 0 || fmt.nBlockAlign == 0) {
    Log::Print("[Sound] Broken fmt chunk: " + name);
    return false;
  }
  outFmt = fmt;
  return true;
}

// =========================
// WAV ローダ
// =========================
/// @details 失敗しても assert で落とさず、空の SoundData（bufferSize == 0）を返す。
///          エディタから任意のパスを指定できるようになったため、壊れたファイルや
///          未対応形式で停止しないようにしている。呼び出し側は bufferSize で判定すること。
SoundData SoundLoadWave(const char *filename) {
  const std::string name = filename ? filename : "";

  std::ifstream file(std::filesystem::path(SoundPathToWide(filename)), std::ios_base::binary);
  if (!file.is_open()) {
    Log::Print("[Sound] Failed to open: " + name);
    return {};
  }
  file.seekg(0, std::ios_base::end);
  const int64_t fileSize = static_cast<int64_t>(file.tellg());
  file.seekg(0, std::ios_base::beg);

  WAVEFORMATEX fmt{};
  int64_t dataOffset = 0;
  uint64_t dataSize = 0;
  if (!SoundParseWaveHeader(file, fileSize, fmt, dataOffset, dataSize, name)) {
    return {};
  }
  if (dataSize > 0xFFFFFFFFull) {
    Log::Print("[Sound] WAV too large for memory playback (use streaming): " + name);
    return {};
  }

  uint32_t pcmSize = static_cast<uint32_t>(dataSize);
  auto pcm = std::make_unique<BYTE[]>(pcmSize);
  file.clear();
  file.seekg(dataOffset, std::ios_base::beg);
  file.read(reinterpret_cast<char *>(pcm.get()), pcmSize);
  if (!file) {
    // 末尾が欠けているファイル。読めた分だけ使う
    pcmSize = static_cast<uint32_t>(file.gcount());
    file.clear();
  }
  if (pcmSize == 0) {
    Log::Print("[Sound] Missing fmt/data chunk: " + name);
    return {};
  }

  SoundData soundData{};
  soundData.wfex = fmt;
  soundData.pBuffer = std::move(pcm);
  soundData.bufferSize = pcmSize;
  return soundData;
}

// =========================
// Media Foundation 初期化
// =========================
bool SoundEnsureMediaFoundation() {
  // ストリーミングのワーカースレッドからも呼ばれ得るので call_once で守る
  static std::once_flag once;
  static bool ok = false;
  std::call_once(once, [] {
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    ok = SUCCEEDED(hr);
    if (!ok) {
      Log::Print(std::format("[Sound] MFStartup failed (hr=0x{:08X})。mp3 等のデコードは無効になります",
                             static_cast<unsigned>(hr)));
    }
  });
  return ok;
}

bool SoundCollapseExtensibleFormat(WAVEFORMATEX &wfex, size_t cb) {
  if (wfex.wFormatTag != WAVE_FORMAT_EXTENSIBLE) {
    wfex.cbSize = 0;
    return true;
  }
  if (cb < sizeof(WAVEFORMATEXTENSIBLE)) {
    return false;
  }
  // SubFormat GUID の先頭 DWORD が 1=PCM / 3=IEEE float
  const auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(&wfex);
  const unsigned long sub = ext->SubFormat.Data1;
  if (sub != WAVE_FORMAT_PCM && sub != WAVE_FORMAT_IEEE_FLOAT) {
    return false;
  }
  wfex.wFormatTag = static_cast<WORD>(sub);
  wfex.cbSize = 0;
  return true;
}

// =========================
// MF を使った汎用オーディオ読み込み（MP3→PCM）
// =========================
/// @brief Media Foundation を使用してオーディオファイルをロードする（MP3 等を PCM にデコード）
/// @param wpath      Wide 文字列のファイルパス
/// @param nameForLog ログ出力用のファイル名
/// @return ロードされた音声データ
/// @note 失敗時は空の SoundData を返す（assert で落とさない）。
static SoundData SoundLoadWithMediaFoundation(const wchar_t *wpath, const std::string &nameForLog) {
  if (!SoundEnsureMediaFoundation()) {
    return {};
  }

  auto fail = [&](const char *what, HRESULT hr) -> SoundData {
    Log::Print(std::format("[Sound] {} failed (hr=0x{:08X}): {}", what, static_cast<unsigned>(hr),
                           nameForLog));
    return {};
  };

  Microsoft::WRL::ComPtr<IMFSourceReader> reader;
  HRESULT hr = MFCreateSourceReaderFromURL(wpath, nullptr, &reader);
  if (FAILED(hr) || !reader) {
    return fail("MFCreateSourceReaderFromURL", hr);
  }

  // 出力を PCM に固定
  Microsoft::WRL::ComPtr<IMFMediaType> outType;
  hr = MFCreateMediaType(&outType);
  if (FAILED(hr)) {
    return fail("MFCreateMediaType", hr);
  }
  hr = outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
  if (FAILED(hr)) {
    return fail("SetGUID(MAJOR_TYPE)", hr);
  }
  hr = outType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
  if (FAILED(hr)) {
    return fail("SetGUID(SUBTYPE)", hr);
  }
  hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr,
                                   outType.Get());
  if (FAILED(hr)) {
    return fail("SetCurrentMediaType", hr);
  }

  // 実際の PCM 出力形式を WAVEFORMATEX（基本形式）として取り出す
  WAVEFORMATEX wfex{};
  auto queryFormat = [&](WAVEFORMATEX &out) -> HRESULT {
    Microsoft::WRL::ComPtr<IMFMediaType> type;
    HRESULT r = reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &type);
    if (FAILED(r) || !type) {
      return FAILED(r) ? r : E_FAIL;
    }
    WAVEFORMATEX *pwfx = nullptr;
    UINT32 cbwfx = 0;
    r = MFCreateWaveFormatExFromMFMediaType(type.Get(), &pwfx, &cbwfx);
    if (FAILED(r) || !pwfx) {
      return FAILED(r) ? r : E_FAIL;
    }
    // マルチチャンネル等では WAVEFORMATEXTENSIBLE が返る。SoundData は WAVEFORMATEX しか
    // 持たないので基本形式に読み替える（読み替えられなければ失敗）
    const bool okFmt = SoundCollapseExtensibleFormat(*pwfx, cbwfx);
    out = *pwfx; // 先頭 sizeof(WAVEFORMATEX) バイトだけコピー
    CoTaskMemFree(pwfx);
    return okFmt ? S_OK : E_FAIL;
  };
  hr = queryFormat(wfex);
  if (FAILED(hr)) {
    return fail("Query output format", hr);
  }

  std::vector<BYTE> pcmBytes;
  for (;;) {
    DWORD flags = 0;
    Microsoft::WRL::ComPtr<IMFSample> sample;
    hr = reader->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr,
                            &flags, nullptr, &sample);
    if (FAILED(hr)) {
      return fail("ReadSample", hr);
    }
    if (flags & MF_SOURCE_READERF_ERROR) {
      return fail("ReadSample (stream error)", E_FAIL);
    }
    if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
      // 途中で出力形式が変わった。同じ形式のまま追記できないので取り直す。
      // （先頭から形式が変わるケースはほぼ無いが、変わった場合はここまでの PCM を捨てる）
      WAVEFORMATEX changed{};
      hr = queryFormat(changed);
      if (FAILED(hr)) {
        return fail("Query output format (changed)", hr);
      }
      if (memcmp(&changed, &wfex, sizeof(WAVEFORMATEX)) != 0) {
        wfex = changed;
        pcmBytes.clear();
      }
    }

    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
      break;
    }
    if (!sample) {
      continue;
    }

    Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
    hr = sample->ConvertToContiguousBuffer(&buffer);
    if (FAILED(hr) || !buffer) {
      return fail("ConvertToContiguousBuffer", hr);
    }

    BYTE *pData = nullptr;
    DWORD cbData = 0;
    hr = buffer->Lock(&pData, nullptr, &cbData);
    if (FAILED(hr)) {
      return fail("IMFMediaBuffer::Lock", hr);
    }

    size_t oldSize = pcmBytes.size();
    pcmBytes.resize(oldSize + cbData);
    memcpy(pcmBytes.data() + oldSize, pData, cbData);

    buffer->Unlock();
  }

  if (pcmBytes.empty()) {
    Log::Print("[Sound] Decoded stream is empty: " + nameForLog);
    return {};
  }

  SoundData sd{};
  sd.wfex = wfex;
  sd.bufferSize = static_cast<unsigned int>(pcmBytes.size());
  sd.pBuffer = std::make_unique<BYTE[]>(sd.bufferSize);
  memcpy(sd.pBuffer.get(), pcmBytes.data(), sd.bufferSize);
  return sd;
}

// =========================
// 拡張子で自動判定して読み込み
// =========================
SoundData SoundLoadAudio(const char *filenameIn) {
  if (!filenameIn || !*filenameIn) {
    return {};
  }
  // ゲーム側 Resources → エンジン側（Chaso/Resources）の順で探す
  const std::string resolvedPath = SoundResolvePath(filenameIn);
  const char *filename = resolvedPath.c_str();
  if (SoundHasExt(filename, ".wav")) {
    return SoundLoadWave(filename);
  }
  // .mp3 以外にも Media Foundation が扱える形式は同じ経路で読める
  if (SoundIsMediaFoundationFormat(filename)) {
    std::wstring w = SoundPathToWide(filename);
    return SoundLoadWithMediaFoundation(w.c_str(), filename);
  }
  Log::Print(std::string("[Sound] Unsupported audio format: ") + filename);
  return {};
}

void SoundUnload(SoundData *soundData) {
  if (!soundData) {
    return;
  }
  soundData->pBuffer.reset();
  soundData->bufferSize = 0;
  soundData->wfex = {};
}

} // namespace Chaso
