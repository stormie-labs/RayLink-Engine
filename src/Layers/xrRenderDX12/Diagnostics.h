#pragma once
#include "Device.h"
#include <d3d12sdklayers.h>
#include <atomic>
#include <wrl/client.h>

namespace dx12
{
// Enable expensive tracking only for an explicitly requested diagnostic run.
inline void EnableRemovalDiagnostics()
{
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedDataSettings> settings;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&settings))))
    {
        settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    }
}

inline void CALLBACK ValidationMessage(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity,
    D3D12_MESSAGE_ID id, LPCSTR text, void*)
{
    // The runtime may invoke this on any thread. Never call the device here.
    static std::atomic<unsigned> errors{}, warnings{};
    if (severity > D3D12_MESSAGE_SEVERITY_WARNING) return;
    if ((severity == D3D12_MESSAGE_SEVERITY_WARNING ? warnings : errors).fetch_add(1) >= 100) return;
    Msg("! DX12 validation severity %u id %u %s", unsigned(severity), unsigned(id), text ? text : "");
    if (severity <= D3D12_MESSAGE_SEVERITY_ERROR) xrLogger::FlushLog();
}

inline HRESULT InstallValidationLog()
{
    Microsoft::WRL::ComPtr<ID3D12InfoQueue1> queue;
    HRESULT hr = Device()->QueryInterface(IID_PPV_ARGS(&queue));
    if (FAILED(hr)) return hr;
    // Static callback with no user data, valid for the device's full lifetime.
    DWORD cookie{};
    return queue->RegisterMessageCallback(ValidationMessage, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
}

inline void ReportRemoval()
{
    if (!Device() || SUCCEEDED(Device()->GetDeviceRemovedReason())) return;
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData> data;
    if (FAILED(Device()->QueryInterface(IID_PPV_ARGS(&data)))) return;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT trace{};
    if (SUCCEEDED(data->GetAutoBreadcrumbsOutput(&trace)))
    {
        unsigned reported = 0;
        for (auto* node = trace.pHeadAutoBreadcrumbNode; node && reported < 16; node = node->pNext)
        {
            if (!node->pLastBreadcrumbValue || !node->pCommandHistory) continue;
            const UINT done = *node->pLastBreadcrumbValue;
            if (done >= node->BreadcrumbCount) continue;
            Msg("! DX12 incomplete list %u/%u, next operation %u", done, node->BreadcrumbCount,
                unsigned(node->pCommandHistory[done]));
            ++reported;
        }
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT page{};
    if (SUCCEEDED(data->GetPageFaultAllocationOutput(&page)) && page.PageFaultVA)
        Msg("! DX12 GPU page fault, live allocation %d, recently freed allocation %d",
            int(page.pHeadExistingAllocationNode != nullptr), int(page.pHeadRecentFreedAllocationNode != nullptr));
}
}
