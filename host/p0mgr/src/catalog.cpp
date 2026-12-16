#include "catalog.h"

#include <cstring>

#include "common.h"
#include "json.h"

namespace p0 {

std::wstring CatalogStore::PngPath(const std::string& pkg) { return IconDir() + L"\\" + Utf8ToWide(pkg) + L".png"; }
std::wstring CatalogStore::IcoPath(const std::string& pkg) { return IconDir() + L"\\" + Utf8ToWide(pkg) + L".ico"; }

namespace {
void PngDims(const std::vector<unsigned char>& png, int& w, int& h) {
    w = 64;
    h = 64;
    if (png.size() < 24) return;
    static const unsigned char kSig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (memcmp(png.data(), kSig, 8) != 0) return;
    int pw = ((int)png[16] << 24) | ((int)png[17] << 16) | ((int)png[18] << 8) | (int)png[19];
    int ph = ((int)png[20] << 24) | ((int)png[21] << 16) | ((int)png[22] << 8) | (int)png[23];
    if (pw > 0 && ph > 0 && pw <= 1024 && ph <= 1024) {
        w = pw;
        h = ph;
    }
}
}  // namespace

bool WritePngAsIco(const std::vector<unsigned char>& png, int w, int h, const std::wstring& icoPath) {
    if (png.empty()) return false;
    // ICONDIR: reserved(2)=0, type(2)=1, count(2)=1
    unsigned char dir[6] = {0, 0, 1, 0, 1, 0};
    // ICONDIRENTRY: w,h(1字节，256→0)、colors=0、reserved=0、planes=1、bpp=32、bytes、offset=22
    unsigned char ent[16] = {0};
    ent[0] = (unsigned char)(w >= 256 ? 0 : w);
    ent[1] = (unsigned char)(h >= 256 ? 0 : h);
    ent[2] = 0;
    ent[3] = 0;
    ent[4] = 1;
    ent[5] = 0;
    ent[6] = 32;
    ent[7] = 0;
    uint32_t n = (uint32_t)png.size();
    ent[8] = (unsigned char)(n & 0xFF);
    ent[9] = (unsigned char)((n >> 8) & 0xFF);
    ent[10] = (unsigned char)((n >> 16) & 0xFF);
    ent[11] = (unsigned char)((n >> 24) & 0xFF);
    uint32_t off = 6 + 16;
    ent[12] = (unsigned char)(off & 0xFF);
    ent[13] = (unsigned char)((off >> 8) & 0xFF);
    ent[14] = (unsigned char)((off >> 16) & 0xFF);
    ent[15] = (unsigned char)((off >> 24) & 0xFF);

    std::string blob;
    blob.reserve(22 + png.size());
    blob.append((const char*)dir, 6);
    blob.append((const char*)ent, 16);
    blob.append((const char*)png.data(), png.size());
    EnsureDir(IconDir());
    return WriteFileAll(icoPath, blob);
}

bool CatalogStore::WriteIcons(const std::string& pkg, const std::vector<unsigned char>& png) {
    if (png.empty()) return false;
    EnsureDir(IconDir());
    bool ok = WriteFileAll(PngPath(pkg), png.data(), png.size());
    int w = 64, h = 64;
    PngDims(png, w, h);
    ok = WritePngAsIco(png, w, h, IcoPath(pkg)) && ok;
    return ok;
}

bool CatalogStore::Save(const std::vector<CatalogApp>& apps) {
    // 图标只落盘文件，catalog.json 里存 ico/png 相对路径（不塞 base64，便于查看）
    Json root = Json::Obj();
    Json arr = Json::Arr();
    for (const auto& a : apps) {
        Json o = Json::Obj();
        o.set("pkg", Json::Str(a.pkg));
        o.set("label", Json::Str(a.label));
        o.set("component", Json::Str(a.component));
        o.set("icon", Json::Str("icons\\" + a.pkg + ".ico"));
        arr.push(std::move(o));
    }
    root.set("apps", std::move(arr));
    root.set("count", Json::Num((double)apps.size()));
    EnsureDir(DataDir());
    bool ok = WriteFileAll(CatalogPath(), root.dump());
    Logf("CATALOG saved apps=%zu -> %s", apps.size(), WideToUtf8(CatalogPath()).c_str());
    return ok;
}

bool CatalogStore::Load(std::vector<CatalogApp>& apps) {
    apps.clear();
    std::string s;
    if (!ReadFileAll(CatalogPath(), s)) return false;
    Json j;
    if (!Json::parse(s, j)) return false;
    for (const auto& a : j["apps"].arr()) {
        CatalogApp ca;
        ca.pkg = a["pkg"].asStr();
        ca.label = a["label"].asStr();
        ca.component = a["component"].asStr();
        if (!ca.pkg.empty()) {
            std::string png;
            if (ReadFileAll(PngPath(ca.pkg), png)) ca.iconPng.assign(png.begin(), png.end());
            apps.push_back(std::move(ca));
        }
    }
    Logf("CATALOG loaded apps=%zu", apps.size());
    return !apps.empty();
}

}  // namespace p0
