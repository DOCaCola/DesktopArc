// SPDX-License-Identifier: MPL-2.0
#include "shell.hpp"
#include <shlwapi.h>
#include <atomic>
#include <set>

namespace arc::user {
namespace {
class VirtualFiles final : public IDataObject {
    std::atomic<ULONG> references{1};
    files::FileList list;
    fs::path cache;
    Fetch fetch;
    std::vector<uint32_t> indices;
    std::vector<FILEDESCRIPTORW> entries;
    std::set<uint32_t> received;
    bool fetching = false;
    const CLIPFORMAT descriptor = CLIPFORMAT(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
    const CLIPFORMAT contents = CLIPFORMAT(RegisterClipboardFormatW(CFSTR_FILECONTENTS));
    const CLIPFORMAT marker = CLIPFORMAT(RegisterClipboardFormatW(L"DesktopArc.VirtualFiles"));
    const CLIPFORMAT effect = CLIPFORMAT(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT));
    static HRESULT memory(STGMEDIUM *medium, const void *header, const void *data = nullptr, size_t size = 0) {
        auto handle = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD) + size);
        if (!handle)
            return E_OUTOFMEMORY;
        auto buffer = static_cast<char *>(GlobalLock(handle));
        if (!buffer) {
            GlobalFree(handle);
            return E_OUTOFMEMORY;
        }
        std::memcpy(buffer, header, sizeof(DWORD));
        if (size)
            std::memcpy(buffer + sizeof(DWORD), data, size);
        GlobalUnlock(handle);
        medium->tymed = TYMED_HGLOBAL;
        medium->hGlobal = handle;
        return S_OK;
    }

  public:
    VirtualFiles(files::FileList source, fs::path target, Fetch request)
        : list(std::move(source)), cache(std::move(target)), fetch(std::move(request)) {
        files::clipboard_roots(list);
        for (int i = 0; i < list.entries_size(); ++i) {
            auto &item = list.entries(i);
            auto name = wide(item.path());
            if (name.size() >= MAX_PATH)
                continue;
            std::replace(name.begin(), name.end(), L'/', wchar_t(92));
            auto &entry = entries.emplace_back();
            entry.dwFlags = FD_ATTRIBUTES | FD_PROGRESSUI | FD_UNICODE;
            entry.dwFileAttributes = item.directory() ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
            if (!item.directory()) {
                entry.dwFlags |= FD_FILESIZE;
                entry.nFileSizeHigh = DWORD(item.size() >> 32);
                entry.nFileSizeLow = DWORD(item.size());
            }
            if (item.modified_ms() > 0 && item.modified_ms() < 910692730085477LL) {
                entry.dwFlags |= FD_WRITESTIME;
                auto ticks = (uint64_t(item.modified_ms()) + 11644473600000ULL) * 10000;
                entry.ftLastWriteTime = {DWORD(ticks), DWORD(ticks >> 32)};
            }
            std::copy(name.begin(), name.end(), entry.cFileName);
            indices.push_back(uint32_t(i));
        }
        if (!descriptor || !contents || !marker || !effect || entries.empty())
            throw std::invalid_argument("no usable clipboard file descriptors");
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (id != IID_IUnknown && id != IID_IDataObject)
            return E_NOINTERFACE;
        *out = static_cast<IDataObject *>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override {
        auto left = --references;
        if (!left)
            delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC *format) override {
        if (!format)
            return E_POINTER;
        if (format->dwAspect != DVASPECT_CONTENT)
            return DV_E_DVASPECT;
        if (format->cfFormat == contents)
            return format->tymed & TYMED_ISTREAM ? S_OK : DV_E_TYMED;
        if (format->cfFormat == descriptor || format->cfFormat == effect || format->cfFormat == marker)
            return format->tymed & TYMED_HGLOBAL ? S_OK : DV_E_TYMED;
        return DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC *format, STGMEDIUM *out) override {
        if (!out)
            return E_POINTER;
        *out = {};
        auto status = QueryGetData(format);
        if (FAILED(status))
            return status;
        if (format->cfFormat == descriptor) {
            DWORD count = DWORD(entries.size());
            return memory(out, &count, entries.data(), entries.size() * sizeof(FILEDESCRIPTORW));
        }
        if (format->cfFormat == effect || format->cfFormat == marker) {
            DWORD copy = DROPEFFECT_COPY;
            return memory(out, &copy);
        }
        if (size_t(format->lindex) >= indices.size())
            return DV_E_LINDEX;
        auto index = indices[format->lindex];
        if (list.entries(index).directory())
            return DV_E_LINDEX;
        if (fetching)
            return E_PENDING;
        try {
            if (!received.contains(index)) {
                fetching = true;
                auto ok = fetch(list.list(), index, cache);
                fetching = false;
                if (!ok)
                    return STG_E_READFAULT;
                received.insert(index);
            }
            auto path = cache / entries[format->lindex].cFileName;
            auto opened = SHCreateStreamOnFileEx(path.c_str(), STGM_READ | STGM_SHARE_DENY_WRITE,
                                                  0, FALSE, nullptr, &out->pstm);
            if (SUCCEEDED(opened))
                out->tymed = TYMED_ISTREAM;
            return opened;
        } catch (...) {
            fetching = false;
            return E_FAIL;
        }
    }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC **formats) override {
        if (direction != DATADIR_GET)
            return E_NOTIMPL;
        FORMATETC types[]{{descriptor, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
                          {contents, nullptr, DVASPECT_CONTENT, -1, TYMED_ISTREAM},
                          {marker, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
                          {effect, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL}};
        return SHCreateStdEnumFmtEtc(DWORD(std::size(types)), types, formats);
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC *, STGMEDIUM *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC *, STGMEDIUM *, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC *, FORMATETC *out) override {
        if (out)
            out->ptd = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC *, DWORD, IAdviseSink *, DWORD *) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA **) override { return OLE_E_ADVISENOTSUPPORTED; }
};
} // namespace

IDataObject *virtual_files(files::FileList list, fs::path cache, Fetch fetch) {
    return new VirtualFiles(std::move(list), std::move(cache), std::move(fetch));
}
} // namespace arc::user
