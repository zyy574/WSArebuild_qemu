#include "shortcut.h"

#include <shlobj.h>
#include <shobjidl.h>

#include <cstring>

#include "catalog.h"
#include "common.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "uuid.lib")

namespace p0 {

static std::wstring SanitizeFileName(const std::wstring& s) {
    std::wstring o;
    for (wchar_t c : s) {
        if (c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' || c == L'"' || c == L'<' ||
            c == L'>' || c == L'|')
            o.push_back(L'_');
        else
            o.push_back(c);
    }
    if (o.empty()) o = L"app";
    return o;
}

std::wstring CreateShortcut(LinkWhere where, const std::string& pkg, const std::string& label) {
    PWSTR base = nullptr;
    REFKNOWNFOLDERID id = (where == LinkWhere::Desktop) ? FOLDERID_Desktop : FOLDERID_Programs;
    if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &base))) {
        Logf("LINK known folder failed");
        return L"";
    }
    std::wstring dir = base;
    CoTaskMemFree(base);
    if (where == LinkWhere::StartMenu) dir += L"\\P0";
    EnsureDir(dir);

    std::wstring display = Utf8ToWide(label.empty() ? pkg : label);
    std::wstring lnk = dir + L"\\" + SanitizeFileName(display) + L".lnk";
    DeleteFileIfExists(lnk);

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&link);
    if (FAILED(hr) || !link) {
        Logf("LINK CoCreateInstance failed hr=0x%08lx", (unsigned long)hr);
        if (SUCCEEDED(hrCo)) CoUninitialize();
        return L"";
    }
    std::wstring exe = ExePath();
    std::wstring args = L"--launch " + Utf8ToWide(pkg);
    std::wstring workDir = ExeDir();
    std::wstring ico = CatalogStore::IcoPath(pkg);
    link->SetPath(exe.c_str());
    link->SetArguments(args.c_str());
    link->SetWorkingDirectory(workDir.c_str());
    link->SetDescription(display.c_str());
    if (FileExists(ico)) link->SetIconLocation(ico.c_str(), 0);

    IPersistFile* pf = nullptr;
    hr = link->QueryInterface(IID_IPersistFile, (void**)&pf);
    bool ok = false;
    if (SUCCEEDED(hr) && pf) {
        ok = SUCCEEDED(pf->Save(lnk.c_str(), TRUE));
        pf->Release();
    }
    link->Release();
    if (SUCCEEDED(hrCo)) CoUninitialize();
    if (ok)
        Logf("LINK created %s -> %s", WideToUtf8(lnk).c_str(), WideToUtf8(args).c_str());
    else
        Logf("LINK save failed %s", WideToUtf8(lnk).c_str());
    return ok ? lnk : L"";
}

}  // namespace p0
