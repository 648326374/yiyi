#include "PdfTask.h"
#include "PdfTextChecks.h"
#include "PdfWorkerClient.h"

#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {

using namespace std::chrono_literals;
using namespace winrt;
using namespace Windows::Data::Json;
using namespace yiyi;

void require(bool value, char const* reason)
{
    if (!value) throw std::runtime_error(reason);
}

JsonObject block(PdfTask const& task, int page)
{
    const auto data = task.page(page);
    require(static_cast<bool>(data), "page was not saved");
    const auto blocks = data.GetNamedArray(L"blocks");
    require(blocks.Size() == 1, "unexpected number of text blocks");
    return blocks.GetObjectAt(0);
}

void checkNumbers()
{
    auto cell = JsonObject::Parse(LR"({"role":"cell","source":"Set mode to 1 or zero at reset."})");
    require(pdfLayoutIssue(cell, L"模式设为 1，复位时设为 0。").empty(), "Spelled zero was rejected as a changed number");
    require(!pdfLayoutIssue(cell, L"模式设为 2，复位时设为 0。").empty(), "A changed numeric value was accepted");
    require(!pdfLayoutIssue(cell, L"模式设为 1，复位时设为 0 或 0。").empty(), "Extra zeros were accepted");
    cell.Insert(L"role", JsonValue::CreateStringValue(L"index"));
    require(!pdfLayoutIssue(cell, L"模式设为 1，复位时设为 0。").empty(), "Index references allowed an extra digit");
}

void checkResponseRetries(std::filesystem::path const& source, std::filesystem::path const& profile,
                          JsonObject const& info, DocumentSettings settings)
{
    settings.provider.protocol = L"responses";
    const std::wstring base(settings.provider.baseUrl);
    const auto start = [&](std::wstring_view scenario) {
        settings.provider.baseUrl = hstring(base + L"/" + std::wstring(scenario));
        auto task = std::make_shared<PdfTask>(profile / scenario);
        task->load(source, info);
        if (scenario == L"auth" || scenario == L"page-failure") {
            task->analyze(-1).get();
            const auto original = task->page(0);
            const auto edited = JsonObject::Parse(original.Stringify());
            if (scenario == L"auth") {
                const auto blocks = edited.GetNamedArray(L"blocks");
                for (int index = 1; index <= 3; ++index) {
                    const auto added = JsonObject::Parse(blocks.GetObjectAt(0).Stringify());
                    added.Insert(L"id", JsonValue::CreateStringValue(hstring(L"failure-" + std::to_wstring(index))));
                    added.Insert(L"source", JsonValue::CreateStringValue(hstring(L"Additional failure " + std::to_wstring(index))));
                    blocks.Append(added);
                }
            } else {
                const auto message = JsonValue::CreateStringValue(L"模拟页面解析错误");
                edited.Insert(L"analysisError", message);
                edited.Insert(L"warning", message);
                edited.Insert(L"blocks", JsonArray{});
            }
            require(task->replacePageStructure(0, original, edited), "Could not save the failure fixture");
        }
        task->start(settings, -1).get();
        return task;
    };
    const auto recovered = start(L"recover")->snapshot();
    require(recovered.state == PdfTaskState::Completed && recovered.completedBlocks == 2,
        "Temporary response failures stopped the whole PDF");

    auto deferred = start(L"defer");
    const auto pending = deferred->snapshot();
    require(pending.state == PdfTaskState::Failed && pending.taskPending && pending.completedBlocks == 1,
        "Persistent empty response should defer only its own block");
    const auto failed = block(*deferred, 0);
    const auto reason = failed.GetNamedString(L"translationError", L"");
    require(failed.GetNamedNumber(L"translationAttempts", 0) == 3 &&
        std::wstring_view(reason).find(L"没有返回可用正文") != std::wstring_view::npos,
        "Deferred response did not keep a useful error and attempt count");

    const auto database = deferred->databasePath();
    deferred.reset();
    {
        pdf::PdfTaskStore oldStore(database);
        const auto metadata = oldStore.metadata();
        const auto workflow = metadata.GetNamedObject(L"workflow");
        workflow.Remove(L"passComplete");
        workflow.Insert(L"error", JsonValue::CreateStringValue(L"连续三个段落的译文未通过校验。可继续重试，已保存完成的段落。"));
        oldStore.save(metadata, {});
    }
    deferred = std::make_shared<PdfTask>(profile / L"defer");
    deferred->load(source, info);
    const auto restored = deferred->snapshot();
    require(restored.state == PdfTaskState::Paused && restored.error.empty() && restored.taskPending && restored.completedBlocks == 1,
        "Reopening a legacy stopped task should offer continuation without its retired error");
    require(block(*deferred, 0).GetNamedString(L"translationError") == reason,
        "Reopening a legacy task lost its block-level error");
    auto changedPreferences = settings;
    changedPreferences.targetLanguage = L"英语";
    changedPreferences.provider.documentContextTokens = 0;
    deferred->retryBlock(0, failed.GetNamedString(L"id"), changedPreferences).get();
    require(deferred->snapshot().state == PdfTaskState::Completed && !deferred->snapshot().taskPending &&
        deferred->snapshot().completedBlocks == 2, "Retrying the last unresolved block did not finish the pending task");

    const auto unauthorized = start(L"auth");
    const auto status = unauthorized->snapshot();
    require(status.state == PdfTaskState::Failed && status.completedBlocks == 1 && status.taskPending &&
        std::wstring_view(status.error).find(L"本轮已处理到末页") != std::wstring_view::npos,
        "Consecutive failures prevented the following page from translating");
    for (const auto& value : unauthorized->page(0).GetNamedArray(L"blocks")) {
        const auto failedBlock = value.GetObject();
        const auto detail = failedBlock.GetNamedString(L"translationError", L"");
        require(failedBlock.GetNamedNumber(L"translationAttempts", 0) == 1 &&
            std::wstring_view(detail).find(L"认证失败（401）") != std::wstring_view::npos,
            "A non-retryable service error was not recorded against its block");
    }

    const auto savedWorkflow = [&] {
        const pdf::PdfTaskStore store(unauthorized->databasePath(), true);
        return store.metadata().GetNamedObject(L"workflow").Stringify();
    };
    const auto parentWorkflow = savedWorkflow();
    unauthorized->retryBlock(0, L"failure-1", settings).get();
    require(unauthorized->snapshot().completedBlocks == 1 && savedWorkflow() == parentWorkflow &&
        std::wstring_view(unauthorized->snapshot().error).find(L"认证失败（401）") != std::wstring_view::npos,
        "A failed block retry overwrote the pending whole-document task");

    unauthorized->retryBlock(0, L"failure-2", settings).get();
    require(unauthorized->snapshot().completedBlocks == 2 && unauthorized->snapshot().error.empty() && savedWorkflow() == parentWorkflow &&
        block(*unauthorized, 1).GetNamedString(L"translation") == L"第二页",
        "A successful block retry failed to preserve the remaining whole-document task");

    auto blockRetry = unauthorized->retryBlock(0, L"failure-3", settings);
    const auto marker = source.parent_path() / L"block-retry-sent";
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!std::filesystem::exists(marker) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(20ms);
    require(std::filesystem::exists(marker) && unauthorized->snapshot().busy, "Block retry did not reach the local endpoint");
    unauthorized->cancel();
    blockRetry.get();
    require(!unauthorized->snapshot().busy && unauthorized->snapshot().completedBlocks == 2 && savedWorkflow() == parentWorkflow,
        "Cancellation of a block retry changed whole-document progress");

    unauthorized->resume(settings.provider).get();
    require(unauthorized->snapshot().state == PdfTaskState::Completed && unauthorized->snapshot().completedBlocks == 5,
        "Continuing after a block retry did not finish the remaining blocks");

    const auto unreadable = start(L"page-failure");
    require(unreadable->snapshot().taskPending && unreadable->snapshot().completedBlocks == 1 &&
        unreadable->issueSummaries().GetObjectAt(0).GetNamedString(L"warning") == L"模拟页面解析错误",
        "A failing page should be recorded without blocking the next page");
}

}

int wmain(int argc, wchar_t** argv)
{
    if (argc != 4) return 2;
    winrt::init_apartment();
    try {
        const std::filesystem::path source = argv[1], profile = argv[2];
        const auto info = inspectPdfAsync(source).get();
        checkNumbers();
        {
            const auto legacy = std::make_shared<PdfTask>(profile / L"legacy");
            legacy->load(source, info);
            legacy->analyze(0).get();
            require(block(*legacy, 0).GetNamedString(L"translation") == L"旧版第一页", "pre-SQLite task was not reconciled");
            auto originalCache = legacy->databasePath();
            require(std::filesystem::exists(originalCache.replace_extension(L".json")), "legacy cache was removed during migration");
        }
        auto task = std::make_shared<PdfTask>(profile);
        task->load(source, info);
        task->analyze(-1).get();
        if (!task->snapshot().error.empty()) throw std::runtime_error(to_string(task->snapshot().error));
        require(task->snapshot().analyzedPages == 2, "both pages should be analyzed");
        require(task->snapshot().totalBlocks == 2, "both text blocks should be available");
        require(!block(*task, 0).GetNamedBoolean(L"protected", false), "Rounded panel was mistaken for intersecting graphics");

        DocumentSettings settings;
        settings.provider.id = L"fixture";
        settings.provider.name = L"Local fixture";
        settings.provider.protocol = L"openai";
        settings.provider.baseUrl = argv[3];
        settings.provider.model = L"fixture-model";
        settings.provider.apiKey = L"fixture-secret";
        settings.provider.documentContextTokens = 32'000;
        auto first = task->start(settings, -1);
        auto snapshot = task->snapshot();
        for (int tries = 0; tries < 250 && snapshot.completedBlocks == 0 && snapshot.busy; ++tries) {
            std::this_thread::sleep_for(20ms);
            snapshot = task->snapshot();
        }
        require(snapshot.completedBlocks == 1, "first translation should be durable while the second request is in flight");
        std::this_thread::sleep_for(250ms);
        task->cancel();
        first.get();
        require(task->snapshot().state == PdfTaskState::Paused, "cancellation should pause the workflow");
        require(block(*task, 0).GetNamedString(L"translation") == L"第一页", "first page translation was lost");

        task = std::make_shared<PdfTask>(profile);
        task->load(source, info);
        require(task->snapshot().taskPending && task->snapshot().target == L"简体中文", "pending task settings were lost");
        auto wrongModel = settings.provider;
        wrongModel.model = L"other";
        try {
            task->resume(wrongModel).get();
            throw std::runtime_error("resume accepted another model");
        } catch (hresult_invalid_argument const&) {
        }

        auto updatedProvider = settings.provider;
        updatedProvider.documentContextTokens = 0;
        task->resume(updatedProvider).get();
        require(task->snapshot().state == PdfTaskState::Completed, "resume did not complete the task");
        require(task->snapshot().completedBlocks == 2, "resume did not translate the remaining block");
        require(block(*task, 1).GetNamedString(L"translation") == L"第二页", "incorrect resumed translation");

        const auto id = block(*task, 0).GetNamedString(L"id");
        const auto originalPage = task->page(0);
        auto tablePage = JsonObject::Parse(originalPage.Stringify());
        const auto cell = tablePage.GetNamedArray(L"blocks").GetObjectAt(0);
        cell.Insert(L"role", JsonValue::CreateStringValue(L"cell"));
        cell.Insert(L"table", JsonValue::CreateStringValue(L"context-test-table"));
        cell.Insert(L"row", JsonValue::CreateNumberValue(1));
        cell.Insert(L"column", JsonValue::CreateNumberValue(1));
        const auto table = JsonObject::Parse(LR"json({"id":"context-test-table","headerRows":0,"inheritedHeaders":[{"column":0,"columnSpan":2,"text":"Inherited column heading"}]})json");
        tablePage.GetNamedObject(L"layout").GetNamedArray(L"regions").Append(table);
        require(task->replacePageStructure(0, originalPage, tablePage), "table prompt test fixture was not saved");
        task->retryBlock(0, id, settings).get();
        require(task->snapshot().state == PdfTaskState::Failed, "invalid replacement should fail validation");
        require(block(*task, 0).GetNamedString(L"translation") == L"第一页", "invalid replacement altered committed translation");
        task->discardTask();

        auto retry = task->retryBlock(0, id, settings);
        const auto marker = source.parent_path() / L"retry-sent";
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (!std::filesystem::exists(marker) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(20ms);
        require(std::filesystem::exists(marker), "cancellation probe did not reach the local endpoint");
        std::this_thread::sleep_for(200ms);
        const auto canceledAt = std::chrono::steady_clock::now();
        task->cancel();
        retry.get();
        require(std::chrono::steady_clock::now() - canceledAt < 650ms, "cancel did not interrupt retry delay promptly");
        require(task->snapshot().state == PdfTaskState::Paused, "cancel during retry did not pause the task");
        task->discardTask();
        require(task->replacePageStructure(0, task->page(0), originalPage), "table fixture could not be restored");

        const auto before = task->page(0);
        task->editBlock(0, id, L"校对后的第一页");
        JsonObject status;
        status.Insert(L"id", JsonValue::CreateStringValue(id));
        status.Insert(L"error", JsonValue::CreateStringValue(L"当前区域排版失败"));
        JsonArray statuses;
        statuses.Append(status);
        require(!task->recordPreviewStatuses(0, statuses, before), "stale preview overwrote an edited page");
        require(task->recordPreviewStatuses(0, statuses, task->page(0)), "current preview review was not saved");
        require(task->issueSummaries().Size() == 1, "current preview issue was missing");

        task->editBlock(0, id, L"第一页");
        const auto current = task->page(0);
        const auto legacyPanel = JsonObject::Parse(current.Stringify());
        legacyPanel.Insert(L"extractionVersion", JsonValue::CreateNumberValue(15));
        const auto legacyBlock = legacyPanel.GetNamedArray(L"blocks").GetObjectAt(0);
        legacyBlock.Insert(L"protected", JsonValue::CreateBooleanValue(true));
        legacyBlock.Insert(L"layoutError", JsonValue::CreateStringValue(L"文字穿过图形边界"));
        require(task->replacePageStructure(0, current, legacyPanel), "Could not seed the legacy rounded-panel fixture");
        JsonArray panelStatuses{nullptr};
        renderPdfTranslationAsync(source, info, task->page(0), 0, 640,
            [&](JsonArray const& statuses) { panelStatuses = statuses; }).get();
        require(panelStatuses && panelStatuses.Size() == 1 && panelStatuses.GetObjectAt(0).GetNamedBoolean(L"fits", false),
            "Saved translation behind a rounded panel was not rendered");
        require(task->recordPreviewStatuses(0, panelStatuses, task->page(0)) &&
            block(*task, 0).GetNamedString(L"layoutError", L"").empty(), "Preview did not clear the old protection warning");
        const auto output = source.parent_path() / L"完整译稿.pdf";
        const auto fullExport = exportPdfAsync(source, task->databasePath(), output, false).get();
        if (!fullExport.GetNamedBoolean(L"saved", false))
            throw std::runtime_error(to_string(fullExport.Stringify()));
        require(fullExport.GetNamedNumber(L"preservedPages") == 0, "intact export unexpectedly retained original blocks");

        JsonObject revision;
        revision.Insert(L"source", JsonValue::CreateStringValue(L"Edited second page"));
        task->reviseBlock(1, block(*task, 1).GetNamedString(L"id"), revision);
        const auto partialPath = source.parent_path() / L"部分译稿.pdf";
        const auto strict = exportPdfAsync(source, task->databasePath(), partialPath, false).get();
        require(!strict.GetNamedBoolean(L"saved", false) && strict.GetNamedNumber(L"preservedPages") == 1,
                "strict export accepted stale source edit");
        require(!std::filesystem::exists(partialPath), "strict export created a destination after rejection");
        const auto partial = exportPdfAsync(source, task->databasePath(), partialPath, true).get();
        require(partial.GetNamedBoolean(L"saved") && partial.GetNamedNumber(L"preservedPages") == 1,
                "partial export should preserve and report the stale page");
        require(partial.GetNamedArray(L"preserved").GetObjectAt(0).GetNamedNumber(L"page") == 2,
                "partial report did not locate the stale text");
        require(std::filesystem::exists(std::filesystem::path(partial.GetNamedString(L"report").c_str())),
                "partial export report was not created");

        const auto secondId = block(*task, 1).GetNamedString(L"id");
        task->editBlock(1, secondId, L"");
        const auto untranslatedPage = task->page(1);
        const auto failedPage = JsonObject::Parse(untranslatedPage.Stringify());
        constexpr auto validationError = L"译文数字与原文不一致，请核对后确认。";
        failedPage.GetNamedArray(L"blocks").GetObjectAt(0).Insert(L"translationError", JsonValue::CreateStringValue(validationError));
        require(task->replacePageStructure(1, untranslatedPage, failedPage), "Could not save the export failure fixture");
        const auto incompletePath = source.parent_path() / L"校验失败译稿.pdf";
        const auto incompleteExport = exportPdfAsync(source, task->databasePath(), incompletePath, true).get();
        require(incompleteExport.GetNamedBoolean(L"saved", false) && incompleteExport.GetNamedNumber(L"preservedPages") == 1,
                "Untranslated segment prevented export or was omitted from the report");
        const auto preserved = incompleteExport.GetNamedArray(L"preserved");
        require(preserved.Size() == 1 && preserved.GetObjectAt(0).GetNamedString(L"id") == secondId &&
            preserved.GetObjectAt(0).GetNamedString(L"reason") == validationError, "Report lost the saved translation error");
        task->keepOriginal(1, secondId);
        const auto kept = exportPdfAsync(source, task->databasePath(), source.parent_path() / L"主动保留原文.pdf", false).get();
        require(kept.GetNamedBoolean(L"saved", false) && kept.GetNamedArray(L"preserved").Size() == 0,
                "Intentionally keeping a segment was reported as an export issue");

        const auto alias = source.parent_path() / L"源文件硬链接.pdf";
        std::filesystem::create_hard_link(source, alias);
        for (const auto& path : {source, alias}) {
            try {
                exportPdfAsync(source, task->databasePath(), path, true).get();
                throw std::runtime_error("export accepted source or source hardlink as destination");
            } catch (hresult_error const&) {
            }
        }

        task->keepOriginal(0, id);
        require(task->snapshot().preservedBlocks == 2, "keep original did not update summary");
        task->resetTranslationsAsync({[&] {
            if (task->snapshot().state == PdfTaskState::Resetting) task->cancel();
        }}).get();
        require(task->snapshot().resetCursor == 0, "cancel did not persist the reset cursor");
        task = std::make_shared<PdfTask>(profile);
        task->load(source, info);
        require(task->snapshot().resetCursor == 0, "reopened task lost its reset cursor");
        task->resetTranslationsAsync().get();
        require(task->snapshot().resetCursor < 0 && task->snapshot().completedBlocks == 0 && !task->snapshot().taskPending,
                "resumed reset left translated content");
        require(block(*task, 0).GetNamedBoolean(L"keep"), "reset discarded a preservation edit");
        checkResponseRetries(source, profile, info, settings);
        return 0;
    } catch (hresult_error const& error) {
        std::cerr << to_string(error.message()) << '\n';
    } catch (std::exception const& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
