/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "widget.h"
#include "world/project_health.h"
#include <future>
#include <map>
#include <memory>
#include <optional>

class ProjectHealthWidget : public Widget
{
public:
    explicit ProjectHealthWidget(Editor* editor);
    void OnVisible() override;
    void OnTick() override;
    void OnTickVisible() override;
    void WaitForJob();

private:
    struct Result
    {
        std::shared_ptr<const spartan::project_health::Report> report;
        std::optional<spartan::project_health::CleanupResult> cleanup;
        std::string error;
    };

    void Start(bool clean);
    const char* CleanupBlocker() const;
    void UpdateRows();
    void DrawActions();
    void DrawFilters();
    void DrawFiles();
    void DrawDetails();
    void Follow(size_t index);

    std::future<Result> m_job;
    Result m_result;
    bool m_cleaning = false;
    uint64_t m_revision = 0;
    std::map<std::string, std::vector<size_t>> m_missing;
    std::string m_plan;
    bool m_browse = false;
    std::map<spartan::project_health::Status, size_t> m_counts;
    std::optional<spartan::project_health::Status> m_filter;
    ImGuiTextFilter m_search;
    std::vector<size_t> m_rows;
    std::vector<size_t> m_history;
    size_t m_selected = SIZE_MAX;
    size_t m_inspected = SIZE_MAX;
    bool m_eligible_only = false;
    bool m_reveal = false;
};
