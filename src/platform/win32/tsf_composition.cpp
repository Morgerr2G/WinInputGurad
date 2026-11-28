#include "platform/win32/tsf_composition.h"
#include <wrl/client.h>

namespace yig::win32 {
LONG composition_from_context(ITfContext* context, LONG imm_bytes) {
    if (!context || imm_bytes < 0) return -1;
    TF_STATUS context_status{};
    // UWP controls may expose neither their CoreText composition through IMM
    // nor its composition objects here. An empty enumeration is not proof that
    // writing a mode or cancelling through IMM is safe for this context.
    if (context->GetStatus(&context_status) != S_OK ||
        (context_status.dwStaticFlags & TS_SS_UWPCONTROL) != 0) return -1;
    LONG result = imm_bytes > 0 ? 1 : -1;
    Microsoft::WRL::ComPtr<ITfContextComposition> compositions;
    Microsoft::WRL::ComPtr<IEnumITfCompositionView> enumeration;
    if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&compositions))) && compositions &&
        compositions->EnumCompositions(&enumeration) == S_OK && enumeration) {
        Microsoft::WRL::ComPtr<ITfCompositionView> composition;
        ULONG count{};
        const HRESULT status = enumeration->Next(1, &composition, &count);
        if (status == S_OK && count != 0) result = 1;
        else if (status == S_FALSE) result = imm_bytes > 0 ? 1 : 0;
    }
    return result;
}
}
