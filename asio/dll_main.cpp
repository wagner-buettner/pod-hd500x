// Minimal in-process COM server for the ASIO driver: class factory,
// DllGetClassObject / DllCanUnloadNow and (un)registration.
//
// Registration (needs admin, done by regsvr32):
//   HKLM\SOFTWARE\Classes\CLSID\{clsid}                 = "POD HD500X (Open)"
//   HKLM\SOFTWARE\Classes\CLSID\{clsid}\InprocServer32  = <dll path>, ThreadingModel=Apartment
//   HKLM\SOFTWARE\ASIO\POD HD500X (Open)                CLSID, Description
#include "pod_asio.h"

#include <olectl.h>  // SELFREG_E_CLASS

#include <new>
#include <string>

namespace {

HMODULE g_module = nullptr;
std::atomic<long> g_lockCount{0};

class ClassFactory final : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }   // static object
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        auto* obj = new (std::nothrow) PodAsio();
        if (!obj) return E_OUTOFMEMORY;
        const HRESULT hr = obj->QueryInterface(riid, ppv);
        obj->Release();  // drop the constructor's reference
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock)
            ++g_lockCount;
        else
            --g_lockCount;
        return S_OK;
    }
};

ClassFactory g_factory;

std::wstring clsidString() {
    wchar_t buf[64];
    StringFromGUID2(CLSID_PodHd500xAsio, buf, 64);
    return buf;
}

const std::wstring kAsioKey = std::wstring(L"SOFTWARE\\ASIO\\") + kDriverNameW;

std::wstring clsidKey() { return L"SOFTWARE\\Classes\\CLSID\\" + clsidString(); }

LSTATUS setString(HKEY root, const std::wstring& path, const wchar_t* name,
                  const std::wstring& value) {
    HKEY k = nullptr;
    LSTATUS r = RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, KEY_WRITE | KEY_WOW64_64KEY,
                                nullptr, &k, nullptr);
    if (r != ERROR_SUCCESS) return r;
    r = RegSetValueExW(k, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                       static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return r;
}

}  // namespace

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!IsEqualCLSID(rclsid, CLSID_PodHd500xAsio)) return CLASS_E_CLASSNOTAVAILABLE;
    return g_factory.QueryInterface(riid, ppv);
}

STDAPI DllCanUnloadNow() {
    return (g_objectCount.load() == 0 && g_lockCount.load() == 0) ? S_OK : S_FALSE;
}

STDAPI DllRegisterServer() {
    wchar_t path[MAX_PATH];
    if (!GetModuleFileNameW(g_module, path, MAX_PATH)) return SELFREG_E_CLASS;
    const std::wstring clsid = clsidString();
    if (setString(HKEY_LOCAL_MACHINE, clsidKey(), nullptr, kDriverNameW) != ERROR_SUCCESS ||
        setString(HKEY_LOCAL_MACHINE, clsidKey() + L"\\InprocServer32", nullptr, path) !=
            ERROR_SUCCESS ||
        setString(HKEY_LOCAL_MACHINE, clsidKey() + L"\\InprocServer32", L"ThreadingModel",
                  L"Apartment") != ERROR_SUCCESS ||
        setString(HKEY_LOCAL_MACHINE, kAsioKey, L"CLSID", clsid) != ERROR_SUCCESS ||
        setString(HKEY_LOCAL_MACHINE, kAsioKey, L"Description", kDriverNameW) != ERROR_SUCCESS) {
        return SELFREG_E_CLASS;  // typically: not running as administrator
    }
    return S_OK;
}

STDAPI DllUnregisterServer() {
    const LSTATUS a = RegDeleteTreeW(HKEY_LOCAL_MACHINE, kAsioKey.c_str());
    const LSTATUS b = RegDeleteTreeW(HKEY_LOCAL_MACHINE, clsidKey().c_str());
    auto ok = [](LSTATUS s) { return s == ERROR_SUCCESS || s == ERROR_FILE_NOT_FOUND; };
    return ok(a) && ok(b) ? S_OK : SELFREG_E_CLASS;
}
