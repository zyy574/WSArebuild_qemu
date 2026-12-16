// 目录缓存：data\catalog.json + data\icons\（PNG 原始 + 生成的 ICO）。
#pragma once
#include <string>
#include <vector>

#include "agent.h"

namespace p0 {

class CatalogStore {
public:
    static bool Save(const std::vector<CatalogApp>& apps);
    static bool Load(std::vector<CatalogApp>& apps);
    static std::wstring PngPath(const std::string& pkg);
    static std::wstring IcoPath(const std::string& pkg);
    // 落盘图标：data\icons\<pkg>.png 与 <pkg>.ico（PNG 压缩 ICO 条目，Vista+）
    static bool WriteIcons(const std::string& pkg, const std::vector<unsigned char>& png);
};

// 把 64x64 PNG 直接封装成 PNG 压缩的 .ico（单条目）
bool WritePngAsIco(const std::vector<unsigned char>& png, int w, int h, const std::wstring& icoPath);

}  // namespace p0
