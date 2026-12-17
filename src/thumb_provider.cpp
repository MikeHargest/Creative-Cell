// cc_thumbs.dll: Explorer's thumbnails of 3D files. A file in the library
// gets the library's own picture (found by its fingerprint; only its first
// and last bytes are read); any other one is drawn here as the library
// draws it (model_loader + soft_render). Windows loads it in an isolated
// process and hands it the file as a stream.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <new>
#include <propsys.h>
#include <shlwapi.h>
#include <thumbcache.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "model_loader.h"
#include "shell_ids.h"
#include "soft_render.h"
#include "stb/stb_image.h"
#include "util.h"

namespace {
const CLSID kClsid = CC_THUMB_CLSID_INIT;
std::atomic<long> g_objects{0}, g_locks{0};
constexpr ULONGLONG kMaxBytes = 512ull * 1024 * 1024;  // bigger files get no thumbnail

// The format from the bytes, when the stream has no name.
std::string sniffExtension(const std::string& d) {
  if (d.size() >= 4 && std::memcmp(d.data(), "glTF", 4) == 0) return ".glb";
  if (d.size() >= 18 && std::memcmp(d.data(), "Kaydara FBX Binary", 18) == 0) return ".fbx";
  if (d.rfind("; FBX", 0) == 0 || d.find("FBXHeaderExtension") < 4096) return ".fbx";
  if (d.size() >= 84) {
    uint32_t n = 0;
    std::memcpy(&n, d.data() + 80, 4);
    if (84 + static_cast<uint64_t>(n) * 50 == d.size()) return ".stl";
  }
  if (d.rfind("solid", 0) == 0 && d.find("facet") < 4096) return ".stl";
  if (d.compare(0, 13, "ISO-10303-21;") == 0) return ".step";
  if (d.rfind("ply", 0) == 0 && (d.size() > 3 && (d[3] == '\n' || d[3] == '\r'))) return ".ply";
  if (d.size() >= 6 && static_cast<unsigned char>(d[0]) == 0x4D && d[1] == 0x4D) return ".3ds";
  if (d.rfind("PK", 0) == 0) return ".3mf";
  {
    const std::string head = d.substr(0, 4096);
    if (head.find("<COLLADA") != std::string::npos) return ".dae";
    if (head.find("<amf") != std::string::npos) return ".amf";
    const size_t at = head.find_first_not_of(" \t\r\n");
    if (at != std::string::npos && head.compare(at, 3, "OFF") == 0) return ".off";
  }
  const size_t first = d.find_first_not_of(" \t\r\n");
  if (first != std::string::npos && d[first] == '{') return ".gltf";
  return ".obj";
}

// `n` bytes of the stream from `at`.
bool readAt(IStream* s, uint64_t at, char* out, size_t n) {
  LARGE_INTEGER li;
  li.QuadPart = static_cast<LONGLONG>(at);
  if (FAILED(s->Seek(li, STREAM_SEEK_SET, nullptr))) return false;
  size_t got = 0;
  while (got < n) {
    ULONG g = 0;
    const HRESULT hr = s->Read(out + got, static_cast<ULONG>(n - got), &g);
    if (FAILED(hr) || g == 0) break;
    got += g;
  }
  return got == n;
}

// The app's own thumbnail of this file, when it's in the library (found by
// the fingerprint of its bytes: the stream has no path): the same picture
// the library shows, matcap and all, without loading the model.
bool libraryThumbnail(IStream* s, uint64_t size, std::vector<uint8_t>& rgba, int& w, int& h) {
  const std::filesystem::path data = defaultDataDir();
  if (data.empty() || size == 0) return false;
  const size_t n = static_cast<size_t>(std::min<uint64_t>(size, kFingerprintSpan));
  std::string head(n, '\0'), tail(n, '\0');
  if (!readAt(s, 0, head.data(), n) || !readAt(s, size - n, tail.data(), n)) return false;
  const uint64_t fp = contentFingerprint(size, head.data(), n, tail.data(), n);
  long long id = 0;
  {
    std::ifstream ref(thumbRefFile(data, fp));
    if (!(ref >> id) || id <= 0) return false;
  }
  std::string png;
  {
    std::ifstream f(data / L"thumbs" / (std::to_wstring(id) + L".png"), std::ios::binary);
    if (!f) return false;
    png.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  }
  int comp = 0;
  unsigned char* px = png.empty() ? nullptr
                                  : stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(png.data()),
                                                          static_cast<int>(png.size()), &w, &h, &comp, 4);
  if (!px) return false;
  rgba.assign(px, px + static_cast<size_t>(w) * h * 4);
  stbi_image_free(px);
  return w > 0 && h > 0;
}

// A top-down 32-bit DIB, BGRA premultiplied, of the RGBA picture (straight
// alpha) shrunk to fit `cx` (each pixel the mean of the ones it covers; a
// smaller picture than asked for is given as it is: Explorer scales it).
HBITMAP toBitmap(const std::vector<uint8_t>& rgba, int w, int h, int cx) {
  const float k = std::min(1.0f, static_cast<float>(cx) / std::max(w, h));
  const int dw = std::max(1, static_cast<int>(w * k + 0.5f)), dh = std::max(1, static_cast<int>(h * k + 0.5f));
  BITMAPINFO bmi = {};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = dw;
  bmi.bmiHeader.biHeight = -dh;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP bmp = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!bmp) return nullptr;
  uint8_t* out = static_cast<uint8_t*>(bits);
  for (int y = 0; y < dh; ++y) {
    const int y0 = y * h / dh, y1 = std::max(y0 + 1, (y + 1) * h / dh);
    for (int x = 0; x < dw; ++x) {
      const int x0 = x * w / dw, x1 = std::max(x0 + 1, (x + 1) * w / dw);
      unsigned r = 0, g = 0, b = 0, a = 0, cnt = 0;
      for (int sy = y0; sy < y1; ++sy) {
        for (int sx = x0; sx < x1; ++sx) {
          const uint8_t* s = &rgba[(static_cast<size_t>(sy) * w + sx) * 4];
          r += s[0] * s[3] / 255u;
          g += s[1] * s[3] / 255u;
          b += s[2] * s[3] / 255u;
          a += s[3];
          ++cnt;
        }
      }
      uint8_t* o = &out[(static_cast<size_t>(y) * dw + x) * 4];
      o[0] = static_cast<uint8_t>(b / cnt);
      o[1] = static_cast<uint8_t>(g / cnt);
      o[2] = static_cast<uint8_t>(r / cnt);
      o[3] = static_cast<uint8_t>(a / cnt);
    }
  }
  return bmp;
}

class ThumbnailProvider : public IThumbnailProvider, public IInitializeWithStream {
 public:
  ThumbnailProvider() { ++g_objects; }
  ~ThumbnailProvider() {
    if (stream_) stream_->Release();
    --g_objects;
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    static const QITAB qit[] = {
        QITABENT(ThumbnailProvider, IInitializeWithStream),
        QITABENT(ThumbnailProvider, IThumbnailProvider),
        {nullptr, 0},
    };
    return QISearch(this, qit, riid, ppv);
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG r = InterlockedDecrement(&refs_);
    if (r == 0) delete this;
    return r;
  }

  HRESULT STDMETHODCALLTYPE Initialize(IStream* stream, DWORD) override {
    if (stream_) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
    stream_ = stream;
    stream_->AddRef();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetThumbnail(UINT cx, HBITMAP* bitmap, WTS_ALPHATYPE* alpha) override {
    if (!stream_ || !bitmap) return E_UNEXPECTED;
    *bitmap = nullptr;
    // The bytes, and the name if the stream knows it.
    STATSTG st = {};
    std::string ext;
    const int want = std::clamp(static_cast<int>(cx), 16, 1024);
    if (SUCCEEDED(stream_->Stat(&st, STATFLAG_DEFAULT))) {
      if (st.pwcsName) {
        const wchar_t* dot = wcsrchr(st.pwcsName, L'.');
        if (dot) ext = lower(toUtf8(dot));
        CoTaskMemFree(st.pwcsName);
      }
      // In the library: its picture (a big file isn't read at all).
      std::vector<uint8_t> pic;
      int w = 0, h = 0;
      if (libraryThumbnail(stream_, st.cbSize.QuadPart, pic, w, h)) {
        if (HBITMAP bmp = toBitmap(pic, w, h, want)) {
          *bitmap = bmp;
          if (alpha) *alpha = WTSAT_ARGB;
          return S_OK;
        }
      }
      if (st.cbSize.QuadPart > kMaxBytes) return E_FAIL;
      LARGE_INTEGER zero = {};
      stream_->Seek(zero, STREAM_SEEK_SET, nullptr);  // (back to the start for the whole read)
    }
    std::string data;
    data.reserve(static_cast<size_t>(st.cbSize.QuadPart));
    char buf[1 << 16];
    for (;;) {
      ULONG got = 0;
      const HRESULT hr = stream_->Read(buf, sizeof buf, &got);
      if (got) data.append(buf, got);
      if (FAILED(hr) || got == 0 || data.size() > kMaxBytes) break;
    }
    if (data.empty() || data.size() > kMaxBytes) return E_FAIL;
    if (!isModelExtension(ext)) ext = sniffExtension(data);

    Model model;
    std::string error;
    if (!loadModelFromMemory(data, ext, model, error)) return E_FAIL;
    data.clear();
    data.shrink_to_fit();
    const RenderMesh mesh = buildRenderMesh(model, 40.0f, false);  // (no wireframe in a thumbnail)
    model = Model();
    // Not in the library: drawn here, as the library would in Clay.
    std::vector<uint8_t> rgba;
    if (!renderThumbnailCpu(mesh, want, rgba)) return E_FAIL;
    HBITMAP bmp = toBitmap(rgba, want, want, want);
    if (!bmp) return E_OUTOFMEMORY;
    *bitmap = bmp;
    if (alpha) *alpha = WTSAT_ARGB;
    return S_OK;
  }

 private:
  LONG refs_ = 1;
  IStream* stream_ = nullptr;
};

class ClassFactory : public IClassFactory {
 public:
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (riid == IID_IUnknown || riid == IID_IClassFactory) {
      *ppv = static_cast<IClassFactory*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return 2; }  // (one static instance)
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
    *ppv = nullptr;
    if (outer) return CLASS_E_NOAGGREGATION;
    auto* p = new (std::nothrow) ThumbnailProvider();
    if (!p) return E_OUTOFMEMORY;
    const HRESULT hr = p->QueryInterface(riid, ppv);
    p->Release();
    return hr;
  }
  HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
    if (lock) ++g_locks;
    else --g_locks;
    return S_OK;
  }
};
ClassFactory g_factory;
}  // namespace

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv) {
  if (clsid != kClsid) return CLASS_E_CLASSNOTAVAILABLE;
  return g_factory.QueryInterface(riid, ppv);
}

STDAPI DllCanUnloadNow() { return g_objects == 0 && g_locks == 0 ? S_OK : S_FALSE; }
