#include "ui/MainWindow.h"
#include "ui/Widgets.h"

#include "app/Format.h"
#include "app/Navigation.h"
#include "app/PathUtil.h"
#include "platform/DragDrop.h"
#include "platform/FileSystem.h"
#include "platform/Shell.h"
#include "search/Export.h"
#include "search/SearchEngine.h"

#include "misc/cpp/imgui_stdlib.h"
#include <SDL3/SDL.h>

namespace ui
{
// SDL may call back from another thread after the search window has closed.
// The dialog owns its result snapshot and never holds a pointer into the UI.
struct SearchFileDialog
{
    std::shared_ptr<const search::Results> exporting;
    std::string initialPath;
    std::string folder, message;
    std::atomic<bool> finished{false};
};

namespace
{
void SDLCALL PickedFile(void* data, const char* const* paths, int)
{
    std::unique_ptr<std::shared_ptr<SearchFileDialog>> owner(static_cast<std::shared_ptr<SearchFileDialog>*>(data));
    SearchFileDialog& dialog = **owner;
    if (!paths) dialog.message = SDL_GetError();
    else if (*paths)
    {
        if (!dialog.exporting) dialog.folder = *paths;
        else if (search::WritePathList(*paths, *dialog.exporting->index, dialog.exporting->rows, dialog.message))
            dialog.message = "Saved " + app::WithThousands(dialog.exporting->rows.size()) + " paths to " + *paths;
    }
    dialog.finished.store(true);
}
}

struct FindFilesState
{
    std::shared_ptr<search::SearchEngine> engine;
    std::string folder, query, message;
    search::Sort sort;
    bool resetScroll = true;
    std::uint32_t selected = search::kInvalidEntry;
    std::unordered_map<std::uint32_t, search::Details> detailCache;
    std::shared_ptr<SearchFileDialog> fileDialog;
};

namespace
{
void Submit(FindFilesState& find, const app::AppState& state, bool rescan = false)
{
    find.resetScroll = true;
    find.selected = search::kInvalidEntry;
    find.detailCache.clear();
    find.message.clear();

    std::vector<std::string> roots;
    if (!find.folder.empty()) roots.push_back(find.folder);
    else
    {
#ifdef _WIN32
        for (const auto& drive : state.drives)
            if (drive.ready && drive.typeName == "Local Disk") roots.push_back(drive.root);
#else
        roots.emplace_back("/"); // the walker already traverses local mounts
#endif
    }
    if (roots.empty() && !find.query.empty()) find.message = "No local drives are available.";
    find.engine->Submit(std::move(roots), find.query, find.sort, rescan);
}

void ChoosePath(FindFilesState& find, std::shared_ptr<const search::Results> exporting = {})
{
    auto dialog = std::make_shared<SearchFileDialog>();
    dialog->exporting = std::move(exporting);
    dialog->initialPath = find.folder;
    find.fileDialog = dialog;
    auto* owner = new std::shared_ptr<SearchFileDialog>(dialog);
    SDL_Window* parent = SDL_GetKeyboardFocus();
    if (dialog->exporting)
    {
        dialog->initialPath = app::JoinPath(find.folder, search::SuggestedExportName(find.query));
        static constexpr SDL_DialogFileFilter filters[] = {{"Text files", "txt"}, {"All files", "*"}};
        SDL_ShowSaveFileDialog(PickedFile, owner, parent, filters, 2, dialog->initialPath.c_str());
    }
    else SDL_ShowOpenFolderDialog(PickedFile, owner, parent, dialog->initialPath.c_str(), false);
}

bool Activate(app::AppState& state, FindFilesState& find, const search::FileIndex& index,
              std::uint32_t id, bool reveal)
{
    find.message.clear();
    if (reveal || index.IsDirectory(id))
    {
        auto& tab = state.active();
        if (!app::NavigateTo(tab, reveal ? index.ParentPath(id) : index.FullPath(id), find.message)) return false;
        if (reveal) tab.selectOnLoad = index.Name(id);
        return true;
    }
    platform::OpenWithShell(index.FullPath(id), find.message);
    return false;
}

bool DrawResults(app::AppState& state, FindFilesState& find, const search::Results& results)
{
    constexpr auto flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg | ImGuiTableFlags_Reorderable |
                           ImGuiTableFlags_Sortable | ImGuiTableFlags_SortTristate | ImGuiTableFlags_ScrollY |
                           ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Hideable;
    if (!ImGui::BeginTable("Matches", 5, flags)) return false;
    if (find.resetScroll) { ImGui::SetScrollY(0); find.resetScroll = false; }
    ImGui::TableSetupScrollFreeze(0, 1);
    using Column = search::Column;
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoHide, 2, static_cast<unsigned>(Column::Name));
    ImGui::TableSetupColumn("Folder", ImGuiTableColumnFlags_WidthStretch, 3, static_cast<unsigned>(Column::Folder));
    ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 5, static_cast<unsigned>(Column::Size));
    ImGui::TableSetupColumn("Modified", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 11, static_cast<unsigned>(Column::Modified));
    ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 4, static_cast<unsigned>(Column::Type));
    ImGui::TableHeadersRow();
    if (auto* specs = ImGui::TableGetSortSpecs(); specs && specs->SpecsDirty)
    {
        search::Sort sort;
        if (specs->SpecsCount)
        {
            sort.column = static_cast<Column>(specs->Specs[0].ColumnUserID);
            sort.ascending = specs->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
        }
        specs->SpecsDirty = false;
        if (sort.column != find.sort.column || sort.ascending != find.sort.ascending)
        {
            find.sort = sort;
            Submit(find, state);
            ImGui::EndTable();
            return false;
        }
    }

    bool close = false;
    const auto& index = *results.index;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(results.rows.size()));
    while (clipper.Step())
    {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
        {
            const auto id = results.rows[static_cast<size_t>(row)];
            ImGui::PushID(static_cast<int>(id));
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const auto rowStart = ImGui::GetCursorScreenPos();
            const std::string label = std::string("###") + index.Name(id);
            const bool clicked = ImGui::Selectable(label.c_str(), id == find.selected,
                ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick |
                ImGuiSelectableFlags_NoAutoClosePopups, {0, ImGui::GetTextLineHeight()});
            ImGui::GetWindowDrawList()->AddText(rowStart, ImGui::GetColorU32(ImGuiCol_Text), index.Name(id));
            if (clicked || ImGui::IsItemClicked(ImGuiMouseButton_Right)) find.selected = id;
            if ((clicked && ImGui::IsMouseDoubleClicked(0)) ||
                (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_Enter)))
                close |= Activate(state, find, index, id, false);
#ifdef _WIN32
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(0))
            {
                platform::DragOutcome outcome;
                platform::DragFilesOut({index.FullPath(id)}, outcome, find.message, false);
                ImGui::GetIO().AddMouseButtonEvent(0, false);
            }
#endif
            if (ImGui::BeginPopupContextItem("Actions"))
            {
                if (ImGui::MenuItem("Open")) close |= Activate(state, find, index, id, false);
                if (ImGui::MenuItem("Open containing folder")) close |= Activate(state, find, index, id, true);
                if (ImGui::MenuItem("Show in system file manager")) platform::ShowInExplorer(index.FullPath(id), find.message);
                ImGui::Separator();
                if (ImGui::MenuItem("Copy path")) ImGui::SetClipboardText(index.FullPath(id).c_str());
                if (ImGui::MenuItem("Copy name")) ImGui::SetClipboardText(index.Name(id));
                ImGui::EndPopup();
            }
            if (ImGui::TableSetColumnIndex(1)) ImGui::TextUnformatted(index.ParentPath(id).c_str());
            search::Details details;
            if (index.At(id).flags & search::EntryFlag_NeedsStat)
            {
                auto [it, inserted] = find.detailCache.try_emplace(id);
                if (inserted) it->second = search::ReadDetails(index, id);
                details = it->second;
            }
            else details = search::ReadDetails(index, id);
            if (ImGui::TableSetColumnIndex(2) && !index.IsDirectory(id))
                ImGui::TextUnformatted(app::HumanSize(details.size).c_str());
            if (ImGui::TableSetColumnIndex(3) && details.modified)
            {
#ifdef _WIN32
                const auto time = (details.modified + 11644473600LL) * 10000000LL;
#else
                const auto time = details.modified;
#endif
                ImGui::TextUnformatted(platform::FormatDateTime(time).c_str());
            }
            if (ImGui::TableSetColumnIndex(4))
            {
                const auto type = search::Type(index, id);
                if (!type.empty()) ImGui::TextUnformatted(type.data(), type.data() + type.size());
            }
            ImGui::PopID();
        }
    }
    ImGui::EndTable();
    return close;
}

void StartSearch(app::AppState& state, UiState& ui, const std::string& folder, const std::string& query)
{
    if (!ui.searchEngine) ui.searchEngine = std::make_shared<search::SearchEngine>();
    ui.findFiles = std::make_shared<FindFilesState>();
    ui.findFiles->engine = ui.searchEngine;
    ui.findFiles->folder = folder;
    ui.findFiles->query = query;
    Submit(*ui.findFiles, state);
}

void CloseSearch(UiState& ui)
{
    if (ui.findFiles) ui.searchEngine->Submit({}, "");
    ui.findFiles.reset();
}
}

void OpenFindFiles(app::AppState& state, UiState& ui, const std::string& folder, const std::string& query)
{
    StartSearch(state, ui, folder, query);
    RequestDialog(ui, Dialog::FindFiles);
}

void DrawFindFiles(app::AppState& state, UiState& ui)
{
    if (ui.dialog != Dialog::FindFiles) return;
    const auto* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, {0.5f, 0.5f});
    ImGui::SetNextWindowSize({vp->WorkSize.x * 0.86f, vp->WorkSize.y * 0.78f}, ImGuiCond_Appearing);
    bool open = true;
    if (!ImGui::BeginPopupModal("Find files", &open, ImGuiWindowFlags_NoSavedSettings))
    {
        CloseSearch(ui);
        return;
    }
    if (!ui.findFiles)
        StartSearch(state, ui, state.active().path, state.active().filter);
    auto& find = *ui.findFiles;
    if (find.fileDialog && find.fileDialog->finished.load())
    {
        if (!find.fileDialog->folder.empty())
        {
            find.folder = find.fileDialog->folder;
            Submit(find, state);
        }
        find.message = find.fileDialog->message;
        find.fileDialog.reset();
    }
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputTextWithHint("##pattern", "File name or pattern, e.g. *.txt", &find.query)) Submit(find, state);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Search in");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.46f);
    if (ImGui::BeginCombo("##scope", find.folder.empty() ? "This PC" : find.folder.c_str()))
    {
        auto choice = [&](const std::string& label, const std::string& path) {
            if (ImGui::Selectable(label.c_str(), find.folder == path) && find.folder != path)
            {
                find.folder = path;
                Submit(find, state);
            }
        };
        choice("This PC", "");
        if (!state.active().path.empty() && !app::IsDriveRoot(state.active().path)) choice(state.active().path, state.active().path);
        for (const auto& drive : state.drives)
            if (drive.ready) choice(drive.displayName, drive.root);
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(find.fileDialog != nullptr);
    if (ImGui::Button("Browse...")) ChoosePath(find);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(find.query.empty());
    if (ImGui::Button("Rescan") || (!find.query.empty() && ImGui::IsKeyPressed(ImGuiKey_F5))) Submit(find, state, true);
    ImGui::EndDisabled();
    const auto status = find.engine->Poll();
    ImGui::SameLine();
    ImGui::BeginDisabled(!status.results || status.results->rows.empty() || find.fileDialog);
    if (ImGui::Button("Save list...")) ChoosePath(find, status.results);
    ImGui::EndDisabled();
#ifdef _WIN32
    if (platform::IsElevated()) MutedText("Administrator window");
    else
    {
        ImGui::BeginDisabled(find.fileDialog != nullptr);
        if (ImGui::Button("Search as administrator") &&
            platform::OpenElevatedSearch(find.folder, find.query, find.message)) open = false;
        TipOnHover("Open this search in a new administrator window for fast NTFS indexing");
        ImGui::EndDisabled();
    }
#endif
    if (status.busy || find.fileDialog) ui.animating = true;
    if (!status.error.empty()) ImGui::TextWrapped("%s", status.error.c_str());
    if (!find.message.empty()) ImGui::TextWrapped("%s", find.message.c_str());
    if (find.query.empty()) MutedText("Type part of a name, or use * and ? as wildcards.");
    else if (status.busy && status.indexing)
        ImGui::Text("%s... %s entries", status.mode == "MFT" ? "Reading NTFS file table" : "Scanning folders",
                    app::WithThousands(status.indexed).c_str());
    else if (status.busy) MutedText("Searching...");
    else if (status.results)
    {
        ImGui::Text("%s matches in %.1f ms  |  %s entries indexed in %.0f ms (%s)",
                    app::WithThousands(status.results->rows.size()).c_str(), status.results->elapsedMs,
                    app::WithThousands(status.indexed).c_str(), status.buildMs, status.mode.c_str());
        if (status.skipped) ImGui::Text("%s folders unreadable", app::WithThousands(status.skipped).c_str());
        if (DrawResults(state, find, *status.results)) open = false;
    }
    if (!open || (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && ImGui::IsKeyPressed(ImGuiKey_Escape)))
    {
        ImGui::CloseCurrentPopup();
        CloseSearch(ui);
    }
    ImGui::EndPopup();
}
}
