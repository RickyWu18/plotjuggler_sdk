// Copyright 2026 Davide Faconti
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "pj_base/sdk/service_traits.hpp"
#include "pj_base/sdk/toolbox_plugin_base.hpp"
#include "pj_plugins/host/plot_view_host_bridge.hpp"
#include "pj_plugins/host/plugin_catalog.hpp"
#include "pj_plugins/host/service_registry_builder.hpp"
#include "pj_plugins/host/toolbox_library.hpp"
#include "pj_plugins/testing/fake_plot_view_host.hpp"
#include "pj_plugins/testing/toolbox_test_store.hpp"

#ifndef PJ_MOCK_TOOLBOX_PLUGIN_PATH
#error "PJ_MOCK_TOOLBOX_PLUGIN_PATH must be defined"
#endif

namespace {

using PJ::ViewAccess;
using PJ::ViewActionCondition;
using PJ::ViewActionGroup;
using PJ::ViewActionInstance;
using PJ::ViewActionPresentation;
using PJ::ViewContextItem;
using PJ::sdk::ViewEvent;
using PJ::sdk::ViewTarget;
using Call = PJ::testing::FakePlotViewHost::ControlCall;

// Mirrors pj_mock::ViewActionDiagnostics in examples/mock_toolbox.cpp.
struct ViewActionDiagnostics {
  int view_action_calls;
  int last_curve_count;
  int last_window_count;
  uint64_t last_view_id;
  int described_curves;
  int64_t rows_read;
  int event_calls;
  uint32_t event_bits;
  int closing_calls;
  int replaced_curves;
};

PJ::PluginDescriptor decodeToolbox(const std::string& manifest) {
  auto d = PJ::decodeManifest("test", PJ::PluginFamily::kToolbox, manifest);
  EXPECT_TRUE(d) << (d ? "" : d.error());
  return d ? *d : PJ::PluginDescriptor{};
}

std::string toolboxManifest(const std::string& extra) {
  return R"({"id":"t","name":"T","version":"1.0.0")" + extra + "}";
}

// --- manifest ----------------------------------------------------------------

TEST(ViewActionManifest, DefaultsWhenKeysAreAbsent) {
  auto d = decodeToolbox(toolboxManifest(R"(,"view_actions":[{"id":"a","label":"A","targets":["plot.xy"]}])"));
  EXPECT_TRUE(d.toolbox_menu);
  ASSERT_EQ(d.view_actions.size(), 1u);
  const auto& a = d.view_actions[0];
  EXPECT_EQ(a.group, ViewActionGroup::kAnalyze);
  EXPECT_EQ(a.access, ViewAccess::kNone);
  EXPECT_EQ(a.instance, ViewActionInstance::kShared);
  EXPECT_EQ(a.presentation, ViewActionPresentation::kInherit);
  EXPECT_TRUE(a.when.empty());
  EXPECT_EQ(a.context, PJ::EnumSet<ViewContextItem>{ViewContextItem::kCurves});
  EXPECT_TRUE(a.targets.contains(ViewTarget::kPlotXy));
  EXPECT_FALSE(a.targets.contains(ViewTarget::kPlotTimeseries));
}

TEST(ViewActionManifest, ExplicitEmptyContextStaysEmpty) {
  auto d = decodeToolbox(
      toolboxManifest(R"(,"view_actions":[{"id":"a","label":"A","targets":["plot.timeseries"],"context":[]}])"));
  ASSERT_EQ(d.view_actions.size(), 1u);
  EXPECT_TRUE(d.view_actions[0].context.empty());
}

TEST(ViewActionManifest, UnknownListWordsAreIgnored) {
  auto d = decodeToolbox(toolboxManifest(
      R"(,"view_actions":[{"id":"a","label":"A","targets":["tab","curve.timeseries"],)"
      R"("when":["has_curves","moon_is_full"],"context":["cursor_time","telepathy"]}])"));
  ASSERT_EQ(d.view_actions.size(), 1u);
  const auto& a = d.view_actions[0];
  EXPECT_EQ(a.targets, PJ::EnumSet<ViewTarget>{ViewTarget::kCurveTimeseries});
  EXPECT_EQ(a.when, PJ::EnumSet<ViewActionCondition>{ViewActionCondition::kHasCurves});
  EXPECT_EQ(a.context, PJ::EnumSet<ViewContextItem>{ViewContextItem::kCursorTime});
  EXPECT_TRUE(d.manifest_warnings.empty());
}

TEST(ViewActionManifest, EntryWithOnlyUnknownTargetsIsLeftOut) {
  auto d = decodeToolbox(toolboxManifest(
      R"(,"view_actions":[{"id":"a","label":"A","targets":["scene.3d"]},)"
      R"({"id":"b","label":"B","targets":["plot.timeseries"]}])"));
  ASSERT_EQ(d.view_actions.size(), 1u);
  EXPECT_EQ(d.view_actions[0].id, "b");
  ASSERT_EQ(d.manifest_warnings.size(), 1u);
  EXPECT_NE(d.manifest_warnings[0].find("'a'"), std::string::npos);
}

TEST(ViewActionManifest, UnknownAccessInstanceOrPresentationLeavesEntryOut) {
  for (const char* bad : {R"("access":"admin")", R"("instance":"per_window")", R"("presentation":"hologram")"}) {
    auto d = decodeToolbox(toolboxManifest(
        std::string(R"(,"view_actions":[{"id":"a","label":"A","targets":["plot.timeseries"],)") + bad + "}]"));
    EXPECT_TRUE(d.view_actions.empty()) << bad;
    ASSERT_EQ(d.manifest_warnings.size(), 1u) << bad;
  }
}

TEST(ViewActionManifest, UnknownGroupFallsBackToAnalyze) {
  auto d = decodeToolbox(
      toolboxManifest(R"(,"view_actions":[{"id":"a","label":"A","targets":["plot.timeseries"],"group":"debug"}])"));
  ASSERT_EQ(d.view_actions.size(), 1u);
  EXPECT_EQ(d.view_actions[0].group, ViewActionGroup::kAnalyze);
  EXPECT_EQ(d.manifest_warnings.size(), 1u);
}

TEST(ViewActionManifest, MalformedEntriesRejectTheManifest) {
  const char* cases[] = {
      R"(,"view_actions":{})",
      R"(,"view_actions":[{"label":"A","targets":["plot.xy"]}])",
      R"(,"view_actions":[{"id":"a","targets":["plot.xy"]}])",
      R"(,"view_actions":[{"id":"a","label":"A"}])",
      R"(,"view_actions":[{"id":"a","label":"A","targets":"plot.xy"}])",
      R"(,"view_actions":[{"id":"a","label":"A","targets":["plot.xy"],"access":1}])",
      R"(,"view_actions":[{"id":"a","label":"A","targets":["plot.xy"]},{"id":"a","label":"B","targets":["plot.xy"]}])",
      R"(,"toolbox_menu":"no")",
  };
  for (const char* extra : cases) {
    EXPECT_FALSE(PJ::decodeManifest("test", PJ::PluginFamily::kToolbox, toolboxManifest(extra))) << extra;
  }
}

TEST(ViewActionManifest, ToolboxMenuFalseWithoutActionsWarns) {
  auto d = decodeToolbox(toolboxManifest(R"(,"toolbox_menu":false)"));
  EXPECT_FALSE(d.toolbox_menu);
  EXPECT_EQ(d.manifest_warnings.size(), 1u);
}

TEST(ViewActionManifest, OtherFamiliesIgnoreTheKeys) {
  auto d = PJ::decodeManifest(
      "test", PJ::PluginFamily::kDataSource, toolboxManifest(R"(,"toolbox_menu":"x","view_actions":5)"));
  ASSERT_TRUE(d) << d.error();
  EXPECT_TRUE(d->view_actions.empty());
}

TEST(ViewActionManifest, MockToolboxDsoDeclaresThreeUsableActions) {
  auto d = PJ::inspectPluginDso(PJ_MOCK_TOOLBOX_PLUGIN_PATH);
  ASSERT_TRUE(d) << d.error();
  ASSERT_EQ(d->view_actions.size(), 3u);
  EXPECT_EQ(d->view_actions[0].id, "show_stats");
  EXPECT_EQ(d->view_actions[0].access, ViewAccess::kRead);
  EXPECT_EQ(d->view_actions[0].presentation, ViewActionPresentation::kFloating);
  EXPECT_EQ(d->view_actions[1].id, "apply_filter");
  EXPECT_EQ(d->view_actions[1].access, ViewAccess::kControl);
  EXPECT_EQ(d->view_actions[2].id, "export_plot");
  EXPECT_EQ(d->view_actions[2].access, ViewAccess::kNone);
  EXPECT_EQ(d->manifest_warnings.size(), 2u);  // needs_admin, scene_only
}

// --- invocation round trip -----------------------------------------------------

PJ::sdk::ViewCurve curve(std::string topic, std::string field, PJ_field_handle_t handle = {}) {
  PJ::sdk::ViewCurve c;
  c.source = PJ_data_source_handle_t{1};
  c.field_handle = handle;
  c.topic = std::move(topic);
  c.field = std::move(field);
  c.dataset = "run1";
  c.qualified_name = "run1:" + c.topic + "/" + c.field;
  c.color_argb = 0xFF112233u;
  return c;
}

TEST(ViewInvocation, SurvivesTheAbiRoundTrip) {
  PJ::sdk::ViewInvocation in;
  in.target = ViewTarget::kCurveTimeseries;
  in.view = PJ::sdk::ViewHandle{42};
  in.curves = {curve("imu", "ax"), curve("imu", "ay")};
  in.curves[1].flags = PJ_VIEW_CURVE_HIDDEN;
  in.curve = in.curves[1];
  in.visible_range = PJ::sdk::DisplayRange{1.5, 3.0};
  in.curve_windows = {{100, 200}, {300, 400}};
  in.cursor_time_s = 2.25;

  const PJ::sdk::ViewInvocationAbi raw(in);
  auto out = PJ::sdk::parseViewInvocation(raw.get());
  ASSERT_TRUE(out) << out.error();
  EXPECT_EQ(out->target, ViewTarget::kCurveTimeseries);
  EXPECT_EQ(out->view.id, 42u);
  ASSERT_EQ(out->curves.size(), 2u);
  EXPECT_EQ(out->curves[0].qualified_name, "run1:imu/ax");
  EXPECT_EQ(out->curves[0].color_argb, 0xFF112233u);
  EXPECT_TRUE(out->curves[1].hidden());
  ASSERT_TRUE(out->curve);
  EXPECT_EQ(out->curve->field, "ay");
  ASSERT_TRUE(out->visible_range);
  EXPECT_DOUBLE_EQ(out->visible_range->t1_s, 3.0);
  EXPECT_EQ(out->curve_windows, (std::vector<PJ::sdk::TimeRange>{{100, 200}, {300, 400}}));
  ASSERT_TRUE(out->cursor_time_s);
  EXPECT_DOUBLE_EQ(*out->cursor_time_s, 2.25);
}

TEST(ViewInvocation, MalformedStructsAreRejected) {
  EXPECT_FALSE(PJ::sdk::parseViewInvocation(nullptr));

  PJ_view_invocation_t raw{};
  raw.struct_size = sizeof(PJ_view_invocation_t);
  raw.target = PJ_VIEW_TARGET_PLOT_TIMESERIES;
  EXPECT_TRUE(PJ::sdk::parseViewInvocation(&raw));

  auto small = raw;
  small.struct_size = 8;
  EXPECT_FALSE(PJ::sdk::parseViewInvocation(&small));

  auto unknown_target = raw;
  unknown_target.target = static_cast<PJ_view_target_t>(99);
  EXPECT_FALSE(PJ::sdk::parseViewInvocation(&unknown_target));

  auto null_curves = raw;
  null_curves.curve_count = 3;
  EXPECT_FALSE(PJ::sdk::parseViewInvocation(&null_curves));
}

// --- bridge rules ------------------------------------------------------------

struct EventLog {
  std::vector<std::pair<uint64_t, uint32_t>> calls;
  static void record(void* user, PJ_view_handle_t view, uint32_t events) noexcept {
    static_cast<EventLog*>(user)->calls.emplace_back(view.id, events);
  }
};

TEST(PlotViewHostBridge, UngrantedHandlesAreRejectedLikeUnknownOnes) {
  PJ::testing::FakePlotViewHost views;
  const auto plot = views.addView({PJ::sdk::ViewKind::kTimeseries, "p", {curve("imu", "ax")}});
  const PJ::sdk::PlotViewHostView reader(views.bridge().plotViewHost());
  const PJ::sdk::PlotViewControlHostView control(views.bridge().plotViewControlHost());

  auto refused = reader.describe(plot);
  ASSERT_FALSE(refused);
  auto unknown = reader.describe(PJ::sdk::ViewHandle{999});
  ASSERT_FALSE(unknown);
  EXPECT_EQ(refused.error().substr(0, 10), unknown.error().substr(0, 10));

  views.grant(plot, ViewAccess::kRead);
  auto described = reader.describe(plot);
  ASSERT_TRUE(described) << described.error();
  EXPECT_EQ(described->title, "p");
  ASSERT_EQ(described->curves.size(), 1u);
  EXPECT_EQ(described->curves[0].qualified_name, "run1:imu/ax");

  EXPECT_FALSE(control.beginEdit(plot));  // read grant: control is refused
  EXPECT_TRUE(views.controlCalls().empty());
}

TEST(PlotViewHostBridge, EditsPairAndDoNotNest) {
  PJ::testing::FakePlotViewHost views;
  const auto plot = views.addView({PJ::sdk::ViewKind::kTimeseries, "p", {curve("imu", "ax")}});
  views.grant(plot, ViewAccess::kControl);
  const PJ::sdk::PlotViewControlHostView control(views.bridge().plotViewControlHost());

  EXPECT_FALSE(control.endEdit(plot));
  ASSERT_TRUE(control.beginEdit(plot));
  EXPECT_FALSE(control.beginEdit(plot));
  ASSERT_TRUE(control.addCurve(plot, {"imu", "az", "run1"}));
  ASSERT_TRUE(control.endEdit(plot));
  ASSERT_EQ(views.controlCalls().size(), 3u);
  EXPECT_EQ(views.controlCalls()[1].kind, Call::Kind::kAddCurve);
  EXPECT_EQ(views.description(plot).curves.size(), 2u);
}

TEST(PlotViewHostBridge, OpenEditIsEndedWhenTheViewCloses) {
  PJ::testing::FakePlotViewHost views;
  const auto plot = views.addView({PJ::sdk::ViewKind::kTimeseries, "p", {}});
  views.grant(plot, ViewAccess::kControl);
  const PJ::sdk::PlotViewControlHostView control(views.bridge().plotViewControlHost());
  ASSERT_TRUE(control.beginEdit(plot));
  views.close(plot);
  ASSERT_EQ(views.controlCalls().size(), 2u);
  EXPECT_EQ(views.controlCalls()[1].kind, Call::Kind::kEndEdit);
  EXPECT_FALSE(views.bridge().accessOf(plot));
}

TEST(PlotViewHostBridge, EventsCoalesceAndClosingIsLastAndAlone) {
  PJ::testing::FakePlotViewHost views;
  const auto plot = views.addView({PJ::sdk::ViewKind::kTimeseries, "p", {}});
  views.grant(plot, ViewAccess::kRead);
  const PJ::sdk::PlotViewHostView reader(views.bridge().plotViewHost());
  EventLog log;
  ASSERT_TRUE(reader.setListener(plot, PJ_view_listener_t{&log, &EventLog::record}));

  views.post(plot, {ViewEvent::kRangeChanged});
  views.post(plot, {ViewEvent::kRangeChanged, ViewEvent::kCurvesChanged});
  views.post(plot, PJ::sdk::ViewEvents(PJ_VIEW_EVENT_CLOSING));  // ignored: closing comes from close()
  views.flush();
  views.flush();
  ASSERT_EQ(log.calls.size(), 1u);
  EXPECT_EQ(log.calls[0].second, PJ_VIEW_EVENT_RANGE_CHANGED | PJ_VIEW_EVENT_CURVES_CHANGED);

  views.post(plot, {ViewEvent::kTitleChanged});
  views.close(plot);
  ASSERT_EQ(log.calls.size(), 3u);
  EXPECT_EQ(log.calls[1].second, uint32_t{PJ_VIEW_EVENT_TITLE_CHANGED});
  EXPECT_EQ(log.calls[2].second, uint32_t{PJ_VIEW_EVENT_CLOSING});

  views.post(plot, {ViewEvent::kRangeChanged});
  views.flush();
  EXPECT_EQ(log.calls.size(), 3u);
  EXPECT_FALSE(reader.describe(plot));
}

TEST(PlotViewHostBridge, XyViewHasNoVisibleRange) {
  PJ::testing::FakePlotViewHost views;
  const auto xy = views.addView({PJ::sdk::ViewKind::kXy, "xy", {}});
  views.grant(xy, ViewAccess::kRead);
  const PJ::sdk::PlotViewHostView reader(views.bridge().plotViewHost());
  EXPECT_FALSE(reader.visibleRange(xy));
  auto described = reader.describe(xy);
  ASSERT_TRUE(described);
  EXPECT_EQ(described->kind, PJ::sdk::ViewKind::kXy);
}

// --- ranged read ---------------------------------------------------------------

constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
constexpr int64_t kMax = std::numeric_limits<int64_t>::max();

TEST(RangedRead, InclusiveEdgesUnboundedSidesAndSwappedEdges) {
  PJ::testing::ToolboxTestStore store;
  store.addTopic("imu").addField("imu", "ax", {10, 20, 30, 40}, {1.0, 2.0, 3.0, 4.0});
  const PJ::sdk::ToolboxHostView host(store.makeHost());
  const PJ_field_handle_t ax{PJ_topic_handle_t{1}, 1};
  ASSERT_TRUE(host.supportsRangedRead());

  auto rows = [&](PJ::sdk::TimeRange range) {
    auto series = host.readSeries(ax, range);
    EXPECT_TRUE(series) << (series ? "" : series.error());
    return series ? series->rowCount() : size_t{999};
  };
  EXPECT_EQ(rows({20, 30}), 2u);
  EXPECT_EQ(rows({30, 20}), 2u);
  EXPECT_EQ(rows({}), 4u);
  EXPECT_EQ(rows(PJ::sdk::TimeRange::from(30)), 2u);
  EXPECT_EQ(rows(PJ::sdk::TimeRange::until(10)), 1u);
  EXPECT_EQ(rows({21, 29}), 0u);

  auto series = host.readSeries(ax, {20, 30});
  ASSERT_TRUE(series);
  EXPECT_EQ(series->timestamps()[0], 20);
  EXPECT_DOUBLE_EQ(series->valuesAsFloat64()[1], 3.0);
  EXPECT_EQ(store.rangedReads().front().t0_ns, 20);
  EXPECT_EQ(PJ::sdk::TimeRange{}.t0_ns, kMin);
  EXPECT_EQ(PJ::sdk::TimeRange{}.t1_ns, kMax);
}

TEST(RangedRead, OlderHostReportsItClearly) {
  PJ::testing::ToolboxTestStore store;
  const auto current = store.makeHost();
  PJ_toolbox_host_vtable_t older = *current.vtable;
  older.struct_size = offsetof(PJ_toolbox_host_vtable_t, read_series_range_arrow);
  const PJ::sdk::ToolboxHostView host(PJ_toolbox_host_t{current.ctx, &older});
  EXPECT_FALSE(host.supportsRangedRead());
  auto series = host.readSeries(PJ_field_handle_t{PJ_topic_handle_t{1}, 1}, PJ::sdk::TimeRange{0, 1});
  ASSERT_FALSE(series);
  EXPECT_NE(series.error().find("older host"), std::string::npos);
}

// --- end to end through the mock toolbox DSO ------------------------------------

class MockToolboxViewActions : public ::testing::Test {
 protected:
  void SetUp() override {
    auto descriptor = PJ::inspectPluginDso(PJ_MOCK_TOOLBOX_PLUGIN_PATH);
    ASSERT_TRUE(descriptor) << descriptor.error();
    actions_ = descriptor->view_actions;
    auto library = PJ::ToolboxLibrary::load(PJ_MOCK_TOOLBOX_PLUGIN_PATH);
    ASSERT_TRUE(library) << library.error();
    handle_ = std::make_unique<PJ::ToolboxHandle>(library->createHandle());
    ASSERT_TRUE(handle_->valid());

    store_.addTopic("imu")
        .addField("imu", "ax", {1'000, 2'000, 3'000, 4'000}, {1, 2, 3, 4})
        .addField("imu", "ay", {1'000, 2'000, 3'000, 4'000}, {5, 6, 7, 8});
    plot_ = views_.addView(
        {PJ::sdk::ViewKind::kTimeseries,
         "plot",
         {curve("imu", "ax", PJ_field_handle_t{PJ_topic_handle_t{1}, 1}),
          curve("imu", "ay", PJ_field_handle_t{PJ_topic_handle_t{1}, 2})}},
        PJ::sdk::ViewVisibleRange{{1.0, 3.0}, {{2'000, 3'000}, {1'000, 4'000}}});

    registry_.registerService<PJ::sdk::ToolboxHostService>(store_.makeHost());
    registry_.registerService<PJ::sdk::ToolboxRuntimeHostService>(store_.makeRuntimeHost());
    views_.registerInto(registry_);
    ASSERT_TRUE(handle_->bind(registry_.view()));
  }

  void TearDown() override {
    views_.bridge().revokeAll();
  }

  const PJ::ViewActionDescriptor& action(std::string_view id) const {
    for (const auto& a : actions_) {
      if (a.id == id) {
        return a;
      }
    }
    throw std::runtime_error("no such action");
  }

  const ViewActionDiagnostics& diagnostics() const {
    return *static_cast<const ViewActionDiagnostics*>(
        handle_->getPluginExtension("pj.experimental.mock_view_actions/draft-1"));
  }

  std::vector<PJ::ViewActionDescriptor> actions_;
  PJ::testing::ToolboxTestStore store_;
  PJ::testing::FakePlotViewHost views_;
  PJ::ServiceRegistryBuilder registry_;
  std::unique_ptr<PJ::ToolboxHandle> handle_;
  PJ::sdk::ViewHandle plot_{};
};

TEST_F(MockToolboxViewActions, ReadActionDescribesListensAndReadsItsWindow) {
  ASSERT_TRUE(handle_->supportsViewActions());
  const auto& show = action("show_stats");
  ASSERT_TRUE(handle_->onViewAction(show.id, views_.invocationFor(plot_, show, ViewTarget::kPlotTimeseries)));
  EXPECT_EQ(diagnostics().last_view_id, plot_.id);
  EXPECT_EQ(diagnostics().last_curve_count, 0);  // context []: no snapshot
  EXPECT_EQ(diagnostics().described_curves, 2);
  EXPECT_EQ(diagnostics().rows_read, 2 + 4);

  views_.emit(plot_, {ViewEvent::kRangeChanged});
  views_.close(plot_);
  EXPECT_EQ(diagnostics().event_calls, 2);
  EXPECT_EQ(diagnostics().closing_calls, 1);
  EXPECT_EQ(diagnostics().event_bits, PJ_VIEW_EVENT_RANGE_CHANGED | PJ_VIEW_EVENT_CLOSING);
}

TEST_F(MockToolboxViewActions, ControlActionReplacesCurvesInOneEdit) {
  const auto& filter = action("apply_filter");
  ASSERT_TRUE(handle_->onViewAction(filter.id, views_.invocationFor(plot_, filter, ViewTarget::kPlotTimeseries)));
  const auto& calls = views_.controlCalls();
  ASSERT_EQ(calls.size(), 4u);
  EXPECT_EQ(calls.front().kind, Call::Kind::kBeginEdit);
  EXPECT_EQ(calls[1].kind, Call::Kind::kReplaceCurve);
  EXPECT_EQ(calls[1].field, "ax");
  EXPECT_EQ(calls[1].new_field, "ax_filtered");
  EXPECT_EQ(calls[1].new_dataset_source, "run1");
  EXPECT_EQ(calls.back().kind, Call::Kind::kEndEdit);
  EXPECT_EQ(views_.description(plot_).curves[1].field, "ay_filtered");
  EXPECT_EQ(views_.description(plot_).curves[1].color_argb, 0xFF112233u);
}

TEST_F(MockToolboxViewActions, NoneActionGetsSnapshotWithoutHandle) {
  const auto& exporter = action("export_plot");
  ASSERT_TRUE(handle_->onViewAction(exporter.id, views_.invocationFor(plot_, exporter, ViewTarget::kPlotTimeseries)));
  EXPECT_EQ(diagnostics().last_view_id, 0u);
  EXPECT_EQ(diagnostics().last_curve_count, 2);
  EXPECT_EQ(diagnostics().last_window_count, 2);
  EXPECT_EQ(diagnostics().rows_read, 2 + 4);
  EXPECT_FALSE(views_.bridge().accessOf(plot_));
}

TEST_F(MockToolboxViewActions, ReadGrantDoesNotUnlockControl) {
  const auto& show = action("show_stats");
  ASSERT_TRUE(handle_->onViewAction(show.id, views_.invocationFor(plot_, show, ViewTarget::kPlotTimeseries)));
  auto filter = action("apply_filter");
  filter.access = ViewAccess::kNone;  // the host built the invocation without a control grant
  auto inv = views_.invocationFor(plot_, filter, ViewTarget::kPlotTimeseries);
  inv.view = plot_;
  auto status = handle_->onViewAction("apply_filter", inv);
  ASSERT_FALSE(status);
  EXPECT_NE(status.error().find("unknown view handle"), std::string::npos);
}

TEST_F(MockToolboxViewActions, UnknownActionIdFails) {
  PJ::sdk::ViewInvocation inv;
  EXPECT_FALSE(handle_->onViewAction("nope", inv));
}

}  // namespace
