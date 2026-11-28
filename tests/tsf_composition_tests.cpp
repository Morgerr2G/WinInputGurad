#include "platform/win32/tsf_composition.h"
#include <iostream>

namespace {
// Only composition metadata is exposed. No real text services, windows, or
// user input are involved, including when the context reports a composition.
class Context final : public ITfContext, public ITfContextComposition,
    public IEnumITfCompositionView, public ITfCompositionView {
public:
    HRESULT status_result{S_OK};
    DWORD static_flags{};
    bool active_composition{};
    HRESULT enumeration_result{S_OK};
    ULONG references{1};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid == IID_IUnknown || iid == __uuidof(ITfContext))
            *result = static_cast<ITfContext*>(this);
        else if (iid == __uuidof(ITfContextComposition))
            *result = static_cast<ITfContextComposition*>(this);
        else if (iid == __uuidof(IEnumITfCompositionView))
            *result = static_cast<IEnumITfCompositionView*>(this);
        else if (iid == __uuidof(ITfCompositionView))
            *result = static_cast<ITfCompositionView*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override { return --references; }
    HRESULT STDMETHODCALLTYPE GetStatus(TF_STATUS* status) override {
        if (!status) return E_POINTER;
        *status = TF_STATUS{};
        status->dwStaticFlags = static_flags;
        return status_result;
    }
    HRESULT STDMETHODCALLTYPE EnumCompositions(IEnumITfCompositionView** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (enumeration_result != S_OK) return enumeration_result;
        *result = static_cast<IEnumITfCompositionView*>(this);
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Next(ULONG count, ITfCompositionView** result, ULONG* fetched) override {
        if (count != 1 || !result || !fetched) return E_INVALIDARG;
        *result = nullptr;
        *fetched = 0;
        if (!active_composition) return S_FALSE;
        *result = static_cast<ITfCompositionView*>(this);
        *fetched = 1;
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RequestEditSession(TfClientId, ITfEditSession*, DWORD, HRESULT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE InWriteSession(TfClientId, BOOL*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSelection(TfEditCookie, ULONG, ULONG, TF_SELECTION*, ULONG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetSelection(TfEditCookie, ULONG, const TF_SELECTION*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetStart(TfEditCookie, ITfRange**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetEnd(TfEditCookie, ITfRange**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetActiveView(ITfContextView**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumViews(IEnumTfContextViews**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetProperty(REFGUID, ITfProperty**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetAppProperty(REFGUID, ITfReadOnlyProperty**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE TrackProperties(const GUID**, ULONG, const GUID**, ULONG, ITfReadOnlyProperty**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumProperties(IEnumTfProperties**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDocumentMgr(ITfDocumentMgr**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateRangeBackup(TfEditCookie, ITfRange*, ITfRangeBackup**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE StartComposition(TfEditCookie, ITfRange*, ITfCompositionSink*, ITfComposition**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE FindComposition(TfEditCookie, ITfRange*, IEnumITfCompositionView**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE TakeOwnership(TfEditCookie, ITfCompositionView*, ITfCompositionSink*, ITfComposition**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumITfCompositionView**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Reset() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Skip(ULONG) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetOwnerClsid(CLSID*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetRange(ITfRange**) override { return E_NOTIMPL; }
};

int checks{}, failures{};
void expect(Context& context, LONG imm_bytes, LONG expected, const char* message) {
    const LONG actual = yig::win32::composition_from_context(&context, imm_bytes);
    const bool passed = actual == expected && context.references == 1;
    ++checks;
    if (!passed) ++failures;
    std::cout << (passed ? "PASS " : "FAIL ") << message
        << " (composition=" << actual << ", expected=" << expected
        << ", references=" << context.references << ")\n";
}
}

int main() {
    Context context;
    expect(context, -1, -1, "failed IMM composition length cannot prove an empty composition");
    expect(context, 0, 0, "desktop empty IMM and TSF are confirmed empty");
    expect(context, 2, 1, "desktop IMM composition survives empty TSF enumeration");
    context.active_composition = true;
    expect(context, 0, 1, "desktop TSF composition survives empty IMM buffer");
    context.active_composition = false;
    context.static_flags = TS_SS_TRANSITORY;
    expect(context, 0, 0, "unrelated desktop context flags remain supported");

    context.static_flags = TS_SS_UWPCONTROL;
    expect(context, 0, -1, "UWP empty IMM and TSF do not prove composition is empty");
    expect(context, 2, -1, "UWP composition cannot authorize an IMM cancellation");
    context.static_flags |= TS_SS_TRANSITORY;
    expect(context, 0, -1, "UWP flag is detected alongside other context flags");

    context.static_flags = 0;
    context.status_result = E_FAIL;
    expect(context, 0, -1, "unreadable context status cannot prove an empty composition");
    expect(context, 2, -1, "unreadable context status cannot authorize an IMM cancellation");
    context.status_result = S_FALSE;
    expect(context, 0, -1, "only successful context status establishes support");

    context.status_result = S_OK;
    context.enumeration_result = E_FAIL;
    expect(context, 0, -1, "desktop unavailable TSF enumeration remains unknown");
    expect(context, 2, 1, "desktop IMM composition remains known if enumeration fails");

    std::cout << checks - failures << " passed, " << failures << " failed\n";
    return failures ? 1 : 0;
}
