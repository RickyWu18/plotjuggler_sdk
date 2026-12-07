/**
 * @file plot_view_host_bridge.hpp
 * @brief Host-side builder of the "pj.plot_view.v1" and
 *        "pj.plot_view_control.v1" services from C++ callbacks.
 *
 * One bridge per toolbox instance (its binding): the host fills the
 * std::function members, registers plotViewHost() / plotViewControlHost() in
 * the ServiceRegistryBuilder it binds that instance with, and grants each view
 * the user's click gives the instance. The bridge owns the access rules of the
 * C contract, so a callback only ever sees a handle granted to this bridge at
 * a sufficient level, and never hand-writes a vtable:
 *   - a handle not granted (or revoked) is rejected with PJ_ERROR_CODE_REJECTED
 *     before any callback runs; a "read" grant is rejected by the control slots
 *     the same way;
 *   - begin_edit / end_edit pairing (no nesting) is checked here, and an edit
 *     still open when a view closes or the bridge is revoked is ended through
 *     `end_edit`;
 *   - events are coalesced: postEvents() ORs kinds per view, flushEvents()
 *     (once per host tick) delivers one call per view; closeView() delivers
 *     what is pending, then PJ_VIEW_EVENT_CLOSING alone, then revokes.
 *
 * Main-thread only, like the services it serves. Non-copyable and
 * non-movable: the registered fat pointers refer to this object, which must
 * outlive the toolbox instance bound to it.
 *
 * @since 1.3.0
 */
// Copyright 2026 Davide Faconti
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "pj_base/expected.hpp"
#include "pj_base/plugin_data_api.h"
#include "pj_base/sdk/plugin_data_api.hpp"
#include "pj_plugins/host/plugin_catalog.hpp"

namespace PJ {

class PlotViewHostBridge {
 public:
  // Host callbacks. Each runs only for a handle this bridge holds; the control
  // callbacks only for a "control" grant. Unset = the slot fails with
  // PJ_ERROR_CODE_INTERNAL ("not available"). An error returned here reaches
  // the plugin as PJ_ERROR_CODE_REJECTED with this message; a throw reaches it
  // as PJ_ERROR_CODE_INTERNAL.

  /// Kind, title and curves of a view, in draw order.
  std::function<Expected<sdk::ViewDescription>(sdk::ViewHandle view)> describe;
  /// Visible X range and per-curve absolute windows (matching describe()'s
  /// curves). Return an error for an XY view.
  std::function<Expected<sdk::ViewVisibleRange>(sdk::ViewHandle view)> visible_range;
  /// Add a curve (pj.plot_tabs.v1 add_curve name resolution).
  std::function<Status(sdk::ViewHandle view, const sdk::ViewSeriesRef& series)> add_curve;
  /// Replace a curve keeping its colour, style and marker visibility.
  std::function<Status(
      sdk::ViewHandle view, const sdk::ViewSeriesRef& old_series, const sdk::ViewSeriesRef& new_series)>
      replace_curve;
  /// Open one undo step. The bridge guarantees no nesting.
  std::function<Status(sdk::ViewHandle view)> begin_edit;
  /// Close the undo step opened by begin_edit.
  std::function<Status(sdk::ViewHandle view)> end_edit;

  PlotViewHostBridge() = default;
  PlotViewHostBridge(const PlotViewHostBridge&) = delete;
  PlotViewHostBridge& operator=(const PlotViewHostBridge&) = delete;
  PlotViewHostBridge(PlotViewHostBridge&&) = delete;
  PlotViewHostBridge& operator=(PlotViewHostBridge&&) = delete;
  ~PlotViewHostBridge() = default;

  /// The fat pointer to register as sdk::PlotViewHostService.
  [[nodiscard]] PJ_plot_view_host_t plotViewHost() noexcept {
    return PJ_plot_view_host_t{this, &viewVtable()};
  }

  /// The fat pointer to register as sdk::PlotViewControlHostService.
  [[nodiscard]] PJ_plot_view_control_host_t plotViewControlHost() noexcept {
    return PJ_plot_view_control_host_t{this, &controlVtable()};
  }

  /// Grant @p view to this binding at @p access. ViewAccess::kNone grants
  /// nothing. Granting again keeps the higher level. @p view must be nonzero.
  void grant(sdk::ViewHandle view, ViewAccess access) {
    PJ_ASSERT(view.id != 0, "view handle 0 means no view");
    if (access == ViewAccess::kNone) {
      return;
    }
    auto& state = views_[view.id];
    if (static_cast<uint8_t>(access) > static_cast<uint8_t>(state.access)) {
      state.access = access;
    }
  }

  /// The level @p view is held at, or nullopt when this binding does not hold it.
  [[nodiscard]] std::optional<ViewAccess> accessOf(sdk::ViewHandle view) const {
    const auto it = views_.find(view.id);
    if (it == views_.end()) {
      return std::nullopt;
    }
    return it->second.access;
  }

  /// Record that @p events happened to @p view. Delivered by the next
  /// flushEvents(). Ignored for a view this binding does not hold. The CLOSING
  /// bit is ignored: use closeView().
  void postEvents(sdk::ViewHandle view, sdk::ViewEvents events) {
    const auto it = views_.find(view.id);
    if (it == views_.end()) {
      return;
    }
    it->second.pending |= events.bits() & ~uint32_t{PJ_VIEW_EVENT_CLOSING};
  }

  /// Deliver every view's pending events: one listener call per view. Views
  /// without a listener drop theirs.
  void flushEvents() {
    std::vector<uint64_t> ids;
    for (const auto& [id, state] : views_) {
      if (state.pending != 0) {
        ids.push_back(id);
      }
    }
    for (const auto id : ids) {
      deliverPending(id);
    }
  }

  /// The view is closing: deliver its pending events, then CLOSING alone, end
  /// an edit still open, and revoke the handle. No-op for a view not held.
  void closeView(sdk::ViewHandle view) {
    auto it = views_.find(view.id);
    if (it == views_.end() || it->second.closing) {
      return;
    }
    it->second.closing = true;
    deliverPending(view.id);
    it = views_.find(view.id);
    if (it != views_.end() && it->second.listener.on_view_events != nullptr) {
      const auto listener = it->second.listener;
      listener.on_view_events(listener.user, view, PJ_VIEW_EVENT_CLOSING);
    }
    endOpenEdit(view);
    views_.erase(view.id);
  }

  /// Drop every grant without notifying the plugin, ending open edits. Call it
  /// before destroying the toolbox instance.
  void revokeAll() {
    std::vector<uint64_t> ids;
    for (const auto& [id, state] : views_) {
      ids.push_back(id);
    }
    for (const auto id : ids) {
      endOpenEdit(sdk::ViewHandle{id});
    }
    views_.clear();
  }

 private:
  struct ViewState {
    ViewAccess access = ViewAccess::kNone;
    PJ_view_listener_t listener{nullptr, nullptr};
    uint32_t pending = 0;
    bool edit_open = false;
    bool closing = false;
  };

  static const PJ_plot_view_host_vtable_t& viewVtable() {
    static const PJ_plot_view_host_vtable_t vt = {
        1, sizeof(PJ_plot_view_host_vtable_t), &describeView, &getViewVisibleRange, &setViewListener,
    };
    return vt;
  }

  static const PJ_plot_view_control_host_vtable_t& controlVtable() {
    static const PJ_plot_view_control_host_vtable_t vt = {
        1, sizeof(PJ_plot_view_control_host_vtable_t), &addViewCurve, &replaceViewCurve, &beginViewEdit, &endViewEdit,
    };
    return vt;
  }

  static constexpr const char* kDomain = "plot_view";

  void deliverPending(uint64_t id) {
    const auto it = views_.find(id);
    if (it == views_.end() || it->second.pending == 0) {
      return;
    }
    const uint32_t events = it->second.pending;
    it->second.pending = 0;
    const auto listener = it->second.listener;
    if (listener.on_view_events != nullptr) {
      listener.on_view_events(listener.user, sdk::ViewHandle{id}, events);
    }
  }

  void endOpenEdit(sdk::ViewHandle view) {
    const auto it = views_.find(view.id);
    if (it == views_.end() || !it->second.edit_open) {
      return;
    }
    it->second.edit_open = false;
    if (end_edit) {
      try {
        (void)end_edit(view);
      } catch (...) {}
    }
  }

  // The state of a handle this binding holds at @p minimum, or nullptr with
  // out_error filled exactly as for an unknown handle.
  ViewState* held(sdk::ViewHandle view, ViewAccess minimum, PJ_error_t* out_error) {
    const auto it = views_.find(view.id);
    if (it == views_.end() || static_cast<uint8_t>(it->second.access) < static_cast<uint8_t>(minimum)) {
      sdk::fillError(out_error, PJ_ERROR_CODE_REJECTED, kDomain, "unknown view handle " + std::to_string(view.id));
      return nullptr;
    }
    return &it->second;
  }

  // Runs a host callback that returns Expected/Status, mapping its outcome to
  // the C convention. `missing` names the callback when it is unset.
  template <class Callback, class OnSuccess>
  static bool invoke(const Callback& callback, const char* missing, PJ_error_t* out_error, OnSuccess&& on_success) {
    if (!callback) {
      sdk::fillError(out_error, PJ_ERROR_CODE_INTERNAL, kDomain, std::string(missing) + " is not available");
      return false;
    }
    try {
      return on_success();
    } catch (const std::exception& e) {
      sdk::fillError(out_error, PJ_ERROR_CODE_INTERNAL, kDomain, std::string(missing) + " threw: " + e.what());
      return false;
    } catch (...) {
      sdk::fillError(out_error, PJ_ERROR_CODE_INTERNAL, kDomain, std::string(missing) + " threw");
      return false;
    }
  }

  static bool reject(PJ_error_t* out_error, const std::string& message) {
    sdk::fillError(out_error, PJ_ERROR_CODE_REJECTED, kDomain, message);
    return false;
  }

  // --- pj.plot_view.v1 -----------------------------------------------------

  static bool describeView(
      void* ctx, PJ_view_handle_t view, PJ_view_description_t* out, PJ_error_t* out_error) noexcept {
    auto* self = static_cast<PlotViewHostBridge*>(ctx);
    if (out == nullptr) {
      return reject(out_error, "describe_view: out is null");
    }
    if (self->held(view, ViewAccess::kRead, out_error) == nullptr) {
      return false;
    }
    return invoke(self->describe, "describe", out_error, [&] {
      auto description = self->describe(view);
      if (!description) {
        return reject(out_error, description.error());
      }
      self->description_ = std::move(*description);
      self->description_curves_.clear();
      for (const auto& curve : self->description_.curves) {
        self->description_curves_.push_back(sdk::detail::toAbiCurve(curve));
      }
      const uint32_t size = out->struct_size;
      if (sdk::fieldCovered(size, offsetof(PJ_view_description_t, kind), sizeof(out->kind))) {
        out->kind = static_cast<PJ_view_kind_t>(self->description_.kind);
      }
      if (sdk::fieldCovered(size, offsetof(PJ_view_description_t, title), sizeof(out->title))) {
        out->title = sdk::toAbiString(self->description_.title);
      }
      if (sdk::fieldCovered(size, offsetof(PJ_view_description_t, curve_count), sizeof(out->curve_count))) {
        out->curves = self->description_curves_.empty() ? nullptr : self->description_curves_.data();
        out->curve_count = self->description_curves_.size();
      }
      return true;
    });
  }

  static bool getViewVisibleRange(
      void* ctx, PJ_view_handle_t view, PJ_view_visible_range_t* out, PJ_error_t* out_error) noexcept {
    auto* self = static_cast<PlotViewHostBridge*>(ctx);
    if (out == nullptr) {
      return reject(out_error, "get_view_visible_range: out is null");
    }
    if (self->held(view, ViewAccess::kRead, out_error) == nullptr) {
      return false;
    }
    return invoke(self->visible_range, "visible_range", out_error, [&] {
      auto range = self->visible_range(view);
      if (!range) {
        return reject(out_error, range.error());
      }
      self->range_windows_.clear();
      for (const auto& window : range->curve_windows) {
        self->range_windows_.push_back(PJ_time_window_ns_t{window.t0_ns, window.t1_ns});
      }
      const uint32_t size = out->struct_size;
      if (sdk::fieldCovered(size, offsetof(PJ_view_visible_range_t, t1_s), sizeof(out->t1_s))) {
        out->t0_s = range->display.t0_s;
        out->t1_s = range->display.t1_s;
      }
      if (sdk::fieldCovered(size, offsetof(PJ_view_visible_range_t, curve_count), sizeof(out->curve_count))) {
        out->curve_windows = self->range_windows_.empty() ? nullptr : self->range_windows_.data();
        out->curve_count = self->range_windows_.size();
      }
      return true;
    });
  }

  static bool setViewListener(
      void* ctx, PJ_view_handle_t view, PJ_view_listener_t listener, PJ_error_t* out_error) noexcept {
    auto* self = static_cast<PlotViewHostBridge*>(ctx);
    ViewState* state = self->held(view, ViewAccess::kRead, out_error);
    if (state == nullptr) {
      return false;
    }
    state->listener = listener.on_view_events != nullptr ? listener : PJ_view_listener_t{nullptr, nullptr};
    return true;
  }

  // --- pj.plot_view_control.v1 ---------------------------------------------

  static Expected<sdk::ViewSeriesRef> parseSeries(const PJ_view_series_ref_t* raw) {
    if (raw == nullptr) {
      return unexpected("series is null");
    }
    if (!sdk::detail::validView(raw->topic) || !sdk::detail::validView(raw->field) ||
        !sdk::detail::validView(raw->dataset_source)) {
      return unexpected("series carries an invalid string view");
    }
    return sdk::ViewSeriesRef{
        sdk::toStringView(raw->topic), sdk::toStringView(raw->field), sdk::toStringView(raw->dataset_source)};
  }

  static bool addViewCurve(
      void* ctx, PJ_view_handle_t view, const PJ_view_series_ref_t* series, PJ_error_t* out_error) noexcept {
    auto* self = static_cast<PlotViewHostBridge*>(ctx);
    if (self->held(view, ViewAccess::kControl, out_error) == nullptr) {
      return false;
    }
    return invoke(self->add_curve, "add_curve", out_error, [&] {
      auto parsed = parseSeries(series);
      if (!parsed) {
        return reject(out_error, "add_view_curve: " + parsed.error());
      }
      auto status = self->add_curve(view, *parsed);
      return status ? true : reject(out_error, status.error());
    });
  }

  static bool replaceViewCurve(
      void* ctx, PJ_view_handle_t view, const PJ_view_series_ref_t* old_series, const PJ_view_series_ref_t* new_series,
      PJ_error_t* out_error) noexcept {
    auto* self = static_cast<PlotViewHostBridge*>(ctx);
    if (self->held(view, ViewAccess::kControl, out_error) == nullptr) {
      return false;
    }
    return invoke(self->replace_curve, "replace_curve", out_error, [&] {
      auto parsed_old = parseSeries(old_series);
      auto parsed_new = parseSeries(new_series);
      if (!parsed_old || !parsed_new) {
        return reject(out_error, "replace_view_curve: " + (!parsed_old ? parsed_old.error() : parsed_new.error()));
      }
      auto status = self->replace_curve(view, *parsed_old, *parsed_new);
      return status ? true : reject(out_error, status.error());
    });
  }

  static bool beginViewEdit(void* ctx, PJ_view_handle_t view, PJ_error_t* out_error) noexcept {
    auto* self = static_cast<PlotViewHostBridge*>(ctx);
    ViewState* state = self->held(view, ViewAccess::kControl, out_error);
    if (state == nullptr) {
      return false;
    }
    if (state->edit_open) {
      return reject(out_error, "begin_view_edit: an edit is already open on this view");
    }
    return invoke(self->begin_edit, "begin_edit", out_error, [&] {
      auto status = self->begin_edit(view);
      if (!status) {
        return reject(out_error, status.error());
      }
      state->edit_open = true;
      return true;
    });
  }

  static bool endViewEdit(void* ctx, PJ_view_handle_t view, PJ_error_t* out_error) noexcept {
    auto* self = static_cast<PlotViewHostBridge*>(ctx);
    ViewState* state = self->held(view, ViewAccess::kControl, out_error);
    if (state == nullptr) {
      return false;
    }
    if (!state->edit_open) {
      return reject(out_error, "end_view_edit: no edit is open on this view");
    }
    return invoke(self->end_edit, "end_edit", out_error, [&] {
      state->edit_open = false;
      auto status = self->end_edit(view);
      return status ? true : reject(out_error, status.error());
    });
  }

  std::map<uint64_t, ViewState> views_;
  sdk::ViewDescription description_;
  std::vector<PJ_view_curve_t> description_curves_;
  std::vector<PJ_time_window_ns_t> range_windows_;
};

}  // namespace PJ
