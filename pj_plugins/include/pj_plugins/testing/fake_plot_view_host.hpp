/**
 * @file fake_plot_view_host.hpp
 * @brief Test helper: in-memory views served through the real
 *        PlotViewHostBridge, for toolboxes that declare view actions.
 *
 * Usage sketch:
 *
 *   PJ::testing::ToolboxTestStore store;
 *   PJ::testing::FakePlotViewHost views;
 *   auto plot = views.addView({.kind = PJ::sdk::ViewKind::kTimeseries, .title = "speed", .curves = {...}},
 *                             PJ::sdk::ViewVisibleRange{{0.0, 10.0}, {{0, 10'000'000'000}}});
 *
 *   PJ::ServiceRegistryBuilder registry;
 *   registry.registerService<PJ::sdk::ToolboxHostService>(store.makeHost());
 *   registry.registerService<PJ::sdk::ToolboxRuntimeHostService>(store.makeRuntimeHost());
 *   views.registerInto(registry);
 *   ASSERT_TRUE(handle.bind(registry.view()));
 *
 *   const auto& action = descriptor.view_actions[0];
 *   ASSERT_TRUE(handle.onViewAction(action.id, views.invocationFor(plot, action,
 * PJ::sdk::ViewTarget::kPlotTimeseries))); views.emit(plot, {PJ::sdk::ViewEvent::kRangeChanged});
 *   EXPECT_EQ(views.controlCalls().size(), 0u);
 *
 * invocationFor() grants the view at the action's declared access, as a host
 * does on the user's click. Control calls are applied to the fake view (a
 * replaced curve keeps its colour and flags) and recorded in order.
 * Single-threaded, like the services it fakes.
 *
 * @since 1.3.0
 */
// Copyright 2026 Davide Faconti
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "pj_base/expected.hpp"
#include "pj_base/sdk/plugin_data_api.hpp"
#include "pj_base/sdk/service_traits.hpp"
#include "pj_plugins/host/plot_view_host_bridge.hpp"
#include "pj_plugins/host/plugin_catalog.hpp"
#include "pj_plugins/host/service_registry_builder.hpp"

namespace PJ::testing {

class FakePlotViewHost {
 public:
  /// One control-service call, as the plugin made it.
  struct ControlCall {
    enum class Kind { kAddCurve, kReplaceCurve, kBeginEdit, kEndEdit };
    Kind kind = Kind::kAddCurve;
    sdk::ViewHandle view{};
    std::string topic;  ///< add: the new curve; replace: the old one
    std::string field;
    std::string dataset_source;
    std::string new_topic;  ///< replace only
    std::string new_field;
    std::string new_dataset_source;
  };

  FakePlotViewHost() {
    bridge_.describe = [this](sdk::ViewHandle view) -> Expected<sdk::ViewDescription> {
      return views_.at(view.id).description;
    };
    bridge_.visible_range = [this](sdk::ViewHandle view) -> Expected<sdk::ViewVisibleRange> {
      const auto& fake = views_.at(view.id);
      if (fake.description.kind == sdk::ViewKind::kXy) {
        return unexpected("an XY view has no time axis");
      }
      if (!fake.visible_range) {
        return unexpected("the fake view has no visible range");
      }
      return *fake.visible_range;
    };
    bridge_.add_curve = [this](sdk::ViewHandle view, const sdk::ViewSeriesRef& series) -> Status {
      calls_.push_back(
          ControlCall{
              ControlCall::Kind::kAddCurve,
              view,
              std::string(series.topic),
              std::string(series.field),
              std::string(series.dataset_source),
              {},
              {},
              {}});
      auto& curves = views_.at(view.id).description.curves;
      if (findCurve(curves, series) == nullptr) {
        sdk::ViewCurve curve;
        curve.topic = std::string(series.topic);
        curve.field = std::string(series.field);
        curve.dataset = std::string(series.dataset_source);
        curve.qualified_name = curve.dataset + ":" + curve.topic + "/" + curve.field;
        curves.push_back(std::move(curve));
      }
      return okStatus();
    };
    bridge_.replace_curve = [this](
                                sdk::ViewHandle view, const sdk::ViewSeriesRef& old_series,
                                const sdk::ViewSeriesRef& new_series) -> Status {
      calls_.push_back(
          ControlCall{
              ControlCall::Kind::kReplaceCurve, view, std::string(old_series.topic), std::string(old_series.field),
              std::string(old_series.dataset_source), std::string(new_series.topic), std::string(new_series.field),
              std::string(new_series.dataset_source)});
      auto* curve = findCurve(views_.at(view.id).description.curves, old_series);
      if (curve == nullptr) {
        return unexpected(
            "curve '" + std::string(old_series.topic) + "/" + std::string(old_series.field) + "' is not in the view");
      }
      curve->topic = std::string(new_series.topic);
      curve->field = std::string(new_series.field);
      curve->dataset = std::string(new_series.dataset_source);
      curve->qualified_name = curve->dataset + ":" + curve->topic + "/" + curve->field;
      curve->field_handle = {};
      return okStatus();
    };
    bridge_.begin_edit = [this](sdk::ViewHandle view) -> Status {
      calls_.push_back(ControlCall{ControlCall::Kind::kBeginEdit, view, {}, {}, {}, {}, {}, {}});
      return okStatus();
    };
    bridge_.end_edit = [this](sdk::ViewHandle view) -> Status {
      calls_.push_back(ControlCall{ControlCall::Kind::kEndEdit, view, {}, {}, {}, {}, {}, {}});
      return okStatus();
    };
  }

  FakePlotViewHost(const FakePlotViewHost&) = delete;
  FakePlotViewHost& operator=(const FakePlotViewHost&) = delete;
  FakePlotViewHost(FakePlotViewHost&&) = delete;
  FakePlotViewHost& operator=(FakePlotViewHost&&) = delete;
  ~FakePlotViewHost() = default;

  /// Add a view. Its curves and range are what describe / visible_range serve.
  /// @p visible_range's curve_windows should match the curves entry for entry.
  sdk::ViewHandle addView(
      sdk::ViewDescription description, std::optional<sdk::ViewVisibleRange> visible_range = std::nullopt) {
    const sdk::ViewHandle handle{next_id_++};
    views_[handle.id] = FakeView{std::move(description), std::move(visible_range)};
    return handle;
  }

  /// The view's current state, mutable: edit it, then emit() the matching event.
  [[nodiscard]] sdk::ViewDescription& description(sdk::ViewHandle view) {
    return views_.at(view.id).description;
  }
  [[nodiscard]] std::optional<sdk::ViewVisibleRange>& visibleRange(sdk::ViewHandle view) {
    return views_.at(view.id).visible_range;
  }

  /// Register both view services in @p registry.
  void registerInto(ServiceRegistryBuilder& registry) {
    registry.registerService<sdk::PlotViewHostService>(bridge_.plotViewHost());
    registry.registerService<sdk::PlotViewControlHostService>(bridge_.plotViewControlHost());
  }

  /// Grant @p view to the bound plugin, as a host does on the user's click.
  void grant(sdk::ViewHandle view, ViewAccess access) {
    bridge_.grant(view, access);
  }

  /// The invocation a host builds when the user chooses @p action on @p view:
  /// grants the view at the declared access and fills the declared context.
  /// @p clicked_curve indexes the view's curves; @p cursor_time_s is the
  /// tracker position for context "cursor_time".
  [[nodiscard]] sdk::ViewInvocation invocationFor(
      sdk::ViewHandle view, const ViewActionDescriptor& action, sdk::ViewTarget target,
      std::optional<size_t> clicked_curve = std::nullopt, double cursor_time_s = 0.0) {
    const auto& fake = views_.at(view.id);
    sdk::ViewInvocation inv;
    inv.target = target;
    if (action.access != ViewAccess::kNone) {
      grant(view, action.access);
      inv.view = view;
    }
    if (action.context.contains(ViewContextItem::kCurve) && clicked_curve) {
      inv.curve = fake.description.curves.at(*clicked_curve);
    }
    if (action.context.contains(ViewContextItem::kCurves)) {
      inv.curves = fake.description.curves;
    }
    const bool has_range = fake.description.kind == sdk::ViewKind::kTimeseries && fake.visible_range;
    if (action.context.contains(ViewContextItem::kVisibleRange) && has_range) {
      inv.visible_range = fake.visible_range->display;
      if (action.context.contains(ViewContextItem::kCurves)) {
        inv.curve_windows = fake.visible_range->curve_windows;
      }
    }
    if (action.context.contains(ViewContextItem::kCursorTime)) {
      inv.cursor_time_s = cursor_time_s;
    }
    return inv;
  }

  /// Deliver @p events for @p view now (post + flush).
  void emit(sdk::ViewHandle view, sdk::ViewEvents events) {
    bridge_.postEvents(view, events);
    bridge_.flushEvents();
  }

  /// Queue @p events without delivering them, to test coalescing with flush().
  void post(sdk::ViewHandle view, sdk::ViewEvents events) {
    bridge_.postEvents(view, events);
  }
  void flush() {
    bridge_.flushEvents();
  }

  /// Close @p view: CLOSING is delivered, then the view and its handle are gone.
  void close(sdk::ViewHandle view) {
    bridge_.closeView(view);
    views_.erase(view.id);
  }

  [[nodiscard]] const std::vector<ControlCall>& controlCalls() const noexcept {
    return calls_;
  }

  /// The bridge itself, for assertions on grants (accessOf()).
  [[nodiscard]] PlotViewHostBridge& bridge() noexcept {
    return bridge_;
  }

 private:
  struct FakeView {
    sdk::ViewDescription description;
    std::optional<sdk::ViewVisibleRange> visible_range;
  };

  static sdk::ViewCurve* findCurve(std::vector<sdk::ViewCurve>& curves, const sdk::ViewSeriesRef& series) {
    for (auto& curve : curves) {
      if (curve.topic == series.topic && curve.field == series.field &&
          (series.dataset_source.empty() || curve.dataset == series.dataset_source)) {
        return &curve;
      }
    }
    return nullptr;
  }

  std::map<uint64_t, FakeView> views_;
  uint64_t next_id_ = 1;
  std::vector<ControlCall> calls_;
  // Declared last: destroyed first, so no callback outlives the state it reads.
  PlotViewHostBridge bridge_;
};

}  // namespace PJ::testing
