#pragma once

#include <chrono>
#include <functional>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>

namespace yiyi {

inline constexpr int documentContextOptions[] = {0, 32'000, 64'000, 128'000, 256'000, 512'000, 1'000'000};

constexpr int normalizeDocumentContextTokens(double value)
{
    for (const int option : documentContextOptions) {
        if (option == value) return option;
    }
    return 0;
}

struct Provider {
    winrt::hstring id;
    winrt::hstring name;
    winrt::hstring protocol;
    winrt::hstring baseUrl;
    winrt::hstring model;
    winrt::hstring apiKey;
    winrt::hstring reasoningEffort;
    winrt::hstring dictionaryMode{L"brief"};
    int documentContextTokens{};
};

void validateProvider(Provider const& provider);
bool isRetryableTextError(winrt::hresult code) noexcept;

// Preview is cumulative and runs on a background thread.
winrt::Windows::Foundation::IAsyncOperation<winrt::hstring> translateAsync(
    Provider provider, winrt::hstring system, winrt::hstring input,
    std::function<void(winrt::hstring const&)> preview = {}, bool probe = false,
    std::chrono::minutes inactivity = std::chrono::minutes(10));

winrt::Windows::Foundation::IAsyncOperation<winrt::hstring> transcribeImageAsync(
    Provider provider, winrt::Windows::Storage::Streams::IBuffer image,
    std::function<void(winrt::hstring const&)> preview = {},
    std::chrono::minutes inactivity = std::chrono::minutes(10));

}
