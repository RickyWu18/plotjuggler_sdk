// Copyright 2026 Davide Faconti
// SPDX-License-Identifier: Apache-2.0

#include <pj_base/sdk/toolbox_plugin_base.hpp>
#include <string>
#include <string_view>

namespace pj_mock {
/// Canonical id for the diagnostics extension exposed by this mock —
/// shared with the corresponding test. Experimental namespace per the v3
/// service-naming rule.
inline constexpr std::string_view kMockDiagnosticsExtensionId = "pj.experimental.mock_diagnostics/draft-1";

/// What the mock observed through its view actions, exposed under this id.
inline constexpr std::string_view kMockViewActionsExtensionId = "pj.experimental.mock_view_actions/draft-1";

struct ViewActionDiagnostics {
  int view_action_calls;
  int last_curve_count;   ///< curves in the last invocation
  int last_window_count;  ///< curve_windows in the last invocation
  uint64_t last_view_id;  ///< invocation.view.id of the last call
  int described_curves;   ///< curves describe() returned in the last "show_stats"
  int64_t rows_read;      ///< samples the last action read through ranged reads
  int event_calls;        ///< onViewEvents() calls
  uint32_t event_bits;    ///< OR of every event kind received
  int closing_calls;      ///< calls carrying ViewEvent::kClosing
  int replaced_curves;    ///< curves the last "apply_filter" replaced
};
}  // namespace pj_mock

namespace {

class MockToolbox : public PJ::ToolboxPluginBase {
 public:
  uint64_t capabilities() const override {
    return 0;  // no dialog — this mock exercises the data plane only
  }

  std::string saveConfig() const override {
    return config_;
  }

  PJ::Status loadConfig(std::string_view config_json) override {
    config_ = std::string(config_json);
    if (toolboxHostBound() && runtimeHostBound() && config_.find("apply_transform") != std::string::npos) {
      applyTransform();
    }
    return PJ::okStatus();
  }

  void onDataChanged() override {
    ++data_changed_count_;
    ++diagnostics_.data_changed_count;
    if (runtimeHostBound()) {
      runtimeHost().notifyDataChanged();
    }
  }

  /// Exercise the E2 plugin-extension path by exposing a tiny diagnostics
  /// POD under the experimental namespace. Hosts that know the id can cast
  /// the returned pointer to read this plugin's diagnostic counters.
  const void* pluginExtension(std::string_view id) override {
    if (id == pj_mock::kMockDiagnosticsExtensionId) {
      return &diagnostics_;
    }
    if (id == pj_mock::kMockViewActionsExtensionId) {
      return &view_diagnostics_;
    }
    return nullptr;
  }

  PJ::Status onViewAction(std::string_view action_id, const PJ::sdk::ViewInvocation& invocation) override {
    auto& d = view_diagnostics_;
    ++d.view_action_calls;
    d.last_curve_count = static_cast<int>(invocation.curves.size());
    d.last_window_count = static_cast<int>(invocation.curve_windows.size());
    d.last_view_id = invocation.view.id;
    d.rows_read = 0;
    if (action_id == "show_stats") {
      return showStats(invocation);
    }
    if (action_id == "apply_filter") {
      return applyFilter(invocation);
    }
    if (action_id == "export_plot") {
      for (size_t i = 0; i < invocation.curve_windows.size(); ++i) {
        readWindow(invocation.curves[i], invocation.curve_windows[i]);
      }
      return PJ::okStatus();
    }
    return PJ::unexpected("mock toolbox: unknown view action '" + std::string(action_id) + "'");
  }

  void onViewEvents(PJ::sdk::ViewHandle, PJ::sdk::ViewEvents events) override {
    ++view_diagnostics_.event_calls;
    view_diagnostics_.event_bits |= events.bits();
    if (events.contains(PJ::sdk::ViewEvent::kClosing)) {
      ++view_diagnostics_.closing_calls;
    }
  }

 private:
  struct Diagnostics {
    int data_changed_count;
  };
  Diagnostics diagnostics_{0};
  pj_mock::ViewActionDiagnostics view_diagnostics_{};

  // Statistics-style action: read the live view and the samples in its window.
  PJ::Status showStats(const PJ::sdk::ViewInvocation& invocation) {
    const auto* views = plotViewHost();
    if (views == nullptr || !invocation.hasView()) {
      return PJ::unexpected("show_stats needs pj.plot_view.v1 and a view handle");
    }
    if (auto status = listenToView(invocation.view); !status) {
      return status;
    }
    auto description = views->describe(invocation.view);
    if (!description) {
      return PJ::unexpected(description.error());
    }
    view_diagnostics_.described_curves = static_cast<int>(description->curves.size());
    auto range = views->visibleRange(invocation.view);
    if (!range) {
      return PJ::unexpected(range.error());
    }
    for (size_t i = 0; i < description->curves.size() && i < range->curve_windows.size(); ++i) {
      readWindow(description->curves[i], range->curve_windows[i]);
    }
    return PJ::okStatus();
  }

  // Filter-style action: replace every curve with its "_filtered" twin as one undo step.
  PJ::Status applyFilter(const PJ::sdk::ViewInvocation& invocation) {
    const auto* control = plotViewControlHost();
    if (control == nullptr || !invocation.hasView()) {
      return PJ::unexpected("apply_filter needs pj.plot_view_control.v1 and a view handle");
    }
    if (auto status = control->beginEdit(invocation.view); !status) {
      return status;
    }
    view_diagnostics_.replaced_curves = 0;
    for (const auto& curve : invocation.curves) {
      const std::string filtered = curve.field + "_filtered";
      const PJ::sdk::ViewSeriesRef replacement{curve.topic, filtered, curve.dataset};
      if (auto status = control->replaceCurve(invocation.view, PJ::sdk::ViewSeriesRef::of(curve), replacement);
          !status) {
        (void)control->endEdit(invocation.view);
        return status;
      }
      ++view_diagnostics_.replaced_curves;
    }
    return control->endEdit(invocation.view);
  }

  void readWindow(const PJ::sdk::ViewCurve& curve, PJ::sdk::TimeRange window) {
    if (!curve.hasFieldHandle()) {
      return;
    }
    auto series = toolboxHost().readSeries(curve.field_handle, window);
    if (series) {
      view_diagnostics_.rows_read += static_cast<int64_t>(series->rowCount());
    }
  }

  void applyTransform() {
    auto host = toolboxHost();

    auto source = host.createDataSource("mock_output");
    if (!source) {
      return;
    }

    auto topic = host.ensureTopic(*source, "transformed");
    if (!topic) {
      return;
    }

    const PJ::sdk::NamedFieldValue fields[] = {{.name = "result", .value = 99.0}};
    auto status = host.appendRecord(*topic, PJ::Timestamp{1000}, PJ::Span<const PJ::sdk::NamedFieldValue>(fields, 1));
    (void)status;

    runtimeHost().notifyDataChanged();
  }

  std::string config_ = "{}";
  int data_changed_count_ = 0;
};

}  // namespace

// The view_actions below cover each acceptance shape (read / control / none),
// plus one entry with an unknown access and one with only unknown targets,
// which a host leaves out.
PJ_TOOLBOX_PLUGIN(
    MockToolbox, R"({"id":"mock-toolbox","name":"Mock Toolbox","version":"1.0.0",)"
                 R"("description":"Test toolbox for protocol and host integration",)"
                 R"("view_actions":[)"
                 R"({"id":"show_stats","label":"Show Statistics","group":"analyze",)"
                 R"("targets":["plot.timeseries","scene.3d"],"when":["has_curves","future_condition"],)"
                 R"("access":"read","instance":"per_target","presentation":"floating","context":[]},)"
                 R"({"id":"apply_filter","label":"Apply Filter","group":"transform",)"
                 R"("targets":["plot.timeseries"],"when":["has_curves"],)"
                 R"("access":"control","instance":"per_target","presentation":"takeover","context":["curves"]},)"
                 R"({"id":"export_plot","label":"Export Plot Data","group":"export",)"
                 R"("targets":["plot.timeseries","curve.timeseries"],"when":["has_curves"],)"
                 R"("access":"none","instance":"shared","presentation":"inherit",)"
                 R"("context":["curves","visible_range","future_context"]},)"
                 R"({"id":"needs_admin","label":"Future","targets":["plot.timeseries"],"access":"admin"},)"
                 R"({"id":"scene_only","label":"Scene","targets":["scene.3d"]}]})")
