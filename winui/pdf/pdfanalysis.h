#pragma once

#include <span>
#include <winrt/Windows.Data.Json.h>

namespace yiyi::pdf {

inline constexpr int nativePdfExtractionVersion = 16;

// Input rectangles and rules use PDF points measured from the top-left of the page.
winrt::Windows::Data::Json::JsonObject analyzePageInput(
    winrt::Windows::Data::Json::JsonObject const& raw, int pageNumber);

// Recheck previously protected text against the current page's rounded backgrounds.
void restoreRoundedPanelText(winrt::Windows::Data::Json::JsonObject const& raw,
    std::span<winrt::Windows::Data::Json::JsonObject const> blocks, double width, double height);

// Carry headers to a geometrically matching table on the immediately following page.
void linkPageTableHeaders(
    winrt::Windows::Data::Json::JsonObject const& previous,
    winrt::Windows::Data::Json::JsonObject const& current);

// Orders located scan lines before they have an OCR transcript.
winrt::Windows::Data::Json::JsonObject analyzeScanRows(
    winrt::Windows::Data::Json::JsonArray const& rows, winrt::Windows::Data::Json::JsonArray const& rules,
    double pageWidth, double pageHeight, int pageNumber);

}
