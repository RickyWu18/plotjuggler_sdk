#pragma once
// Copyright 2026 Davide Faconti
// SPDX-License-Identifier: Apache-2.0

/**
 * @file plugin_catalog.hpp
 * @brief Plugin discovery from each DSO's embedded manifest.
 *
 * Plugin DSOs export a family-specific vtable whose `manifest_json` field is
 * the source of truth for local plugin metadata. Dialogs compiled against the
 * original v4.0 protocol may lack that tail slot; the scanner falls back to
 * their legacy `create()` + `get_manifest()` path. The scanner walks plugin
 * files, inspects those exports, parses the embedded manifest, and reports both
 * valid descriptors and diagnostics for candidates that could not be used.
 */

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "pj_base/expected.hpp"
#include "pj_base/sdk/plugin_data_api.hpp"

namespace PJ {

/// Plugin family inferred from the DSO's exported protocol vtable.
enum class PluginFamily : uint32_t {
  kUnknown = 0,
  kDataSource = 1,
  kMessageParser = 2,
  kToolbox = 3,
  kDialog = 4,
  kWidget = 5,  ///< @since 0.39.0
};

/// One widget type a Widget plugin library offers, from the manifest's `widgets` array.
/// @since 0.39.0
struct WidgetTypeDescriptor {
  std::string type;           ///< stable id within the library; recorded in layouts, never renamed
  std::string name;           ///< display name
  std::string icon;           ///< inline SVG markup; empty when the manifest gives none
  std::string settings_json;  ///< raw JSON array of the user-editable settings declaration; "[]" when absent
};

/// A set of enumerators, for the view-action keys that hold a list. Each
/// enumerator's value must be below 32.
/// @since 1.3.0
template <class Enum>
class EnumSet {
 public:
  constexpr EnumSet() noexcept = default;
  constexpr EnumSet(std::initializer_list<Enum> values) noexcept {
    for (auto value : values) {
      insert(value);
    }
  }
  constexpr void insert(Enum value) noexcept {
    bits_ |= bit(value);
  }
  [[nodiscard]] constexpr bool contains(Enum value) const noexcept {
    return (bits_ & bit(value)) != 0;
  }
  [[nodiscard]] constexpr bool empty() const noexcept {
    return bits_ == 0;
  }
  constexpr bool operator==(const EnumSet&) const noexcept = default;

 private:
  static constexpr uint32_t bit(Enum value) noexcept {
    return uint32_t{1} << static_cast<uint32_t>(value);
  }
  uint32_t bits_ = 0;
};

/// Manifest `access` of a view action: what the user's click grants.
/// @since 1.3.0
enum class ViewAccess : uint8_t {
  kNone = 0,     ///< "none": the invocation snapshot only
  kRead = 1,     ///< "read": a view handle and pj.plot_view.v1
  kControl = 2,  ///< "control": read plus pj.plot_view_control.v1
};

/// Manifest `group`: the menu section. @since 1.3.0
enum class ViewActionGroup : uint8_t { kAnalyze, kTransform, kAnnotate, kExport };

/// Manifest `instance`. @since 1.3.0
enum class ViewActionInstance : uint8_t {
  kShared,     ///< "shared": the plugin's single instance
  kPerTarget,  ///< "per_target": one instance per (plugin, target), destroyed with the target
};

/// Manifest `presentation`. @since 1.3.0
enum class ViewActionPresentation : uint8_t { kInherit, kFloating, kTakeover, kDock, kTab };

/// Manifest `when` conditions, combined with AND. @since 1.3.0
enum class ViewActionCondition : uint8_t {
  kHasCurves,         ///< "has_curves"
  kHasVisibleCurves,  ///< "has_visible_curves"
  kHasNumericCurve,   ///< "has_numeric_curve"
  kIsStreaming,       ///< "is_streaming"
  kNotStreaming,      ///< "not_streaming"
};

/// Manifest `context`: what the invocation snapshot carries. @since 1.3.0
enum class ViewContextItem : uint8_t {
  kCurve,         ///< "curve"
  kCurves,        ///< "curves"
  kVisibleRange,  ///< "visible_range"
  kCursorTime,    ///< "cursor_time"
};

/// One entry of a toolbox manifest's `view_actions`, validated: a host shows
/// and dispatches it as is. Entries the decoder could not honour are absent
/// (see PluginDescriptor::manifest_warnings).
/// @since 1.3.0
struct ViewActionDescriptor {
  std::string id;     ///< unique within the plugin; passed to on_view_action
  std::string label;  ///< menu text
  std::string icon;   ///< inline SVG; empty when absent
  ViewActionGroup group = ViewActionGroup::kAnalyze;
  EnumSet<sdk::ViewTarget> targets;  ///< never empty
  EnumSet<ViewActionCondition> when;
  ViewAccess access = ViewAccess::kNone;
  ViewActionInstance instance = ViewActionInstance::kShared;
  ViewActionPresentation presentation = ViewActionPresentation::kInherit;
  EnumSet<ViewContextItem> context{ViewContextItem::kCurves};
};

/// Plugin descriptor parsed from a DSO's embedded manifest.
/// All fields except `dso_path`, `family`, `id`, `name`, and `version` are
/// optional and may be empty.
struct PluginDescriptor {
  std::filesystem::path dso_path;

  uint32_t abi_major = 0;
  PluginFamily family = PluginFamily::kUnknown;

  std::string id;
  std::string name;
  std::string version;
  std::string min_plotjuggler_version;  ///< optional application-release expectation; advisory host policy
  std::string description;
  std::string category;
  std::vector<std::string> encoding;         ///< for message parsers (one or more)
  std::vector<std::string> file_extensions;  ///< for data sources
  std::vector<std::string> capabilities;     ///< optional capability tags
  /// Optional SDK contract floor; "" means undeclared. This is a hard host-side
  /// load gate, distinct from both the application release and the compile SDK.
  std::string min_sdk_required;
  /// Optional full-feature floor: the SDK release at which every capability
  /// this plugin uses is available ("" in manifests that do not declare it).
  /// min_sdk_required remains the FUNCTIONING floor; a host between the two
  /// runs the plugin with some optional features inactive. Informational, for
  /// host degradation display — never an admission criterion.
  std::string suggested_sdk_version;
  /// Optional short label (e.g. "AI") a host may show next to objects this plugin
  /// creates; "" when undeclared. What a host shows instead (the plugin name,
  /// nothing) is host policy. At most 8 characters are advised; a host may truncate.
  /// @since 0.38.0
  std::string badge;
  /// Widget plugins only: the widget types the library offers (non-empty for kWidget).
  /// @since 0.39.0
  std::vector<WidgetTypeDescriptor> widgets;
  /// Widget plugins only: Qt modules the library declares it links, from the manifest's `qt_modules`.
  /// @since 0.39.0
  std::vector<std::string> qt_modules;
  /// Toolbox plugins only: the manifest's `view_actions` this host can honour.
  /// @since 1.3.0
  std::vector<ViewActionDescriptor> view_actions;
  /// Toolbox plugins only: manifest `toolbox_menu` (default true). False means
  /// the plugin is reachable only through its view actions.
  /// @since 1.3.0
  bool toolbox_menu = true;
  /// Non-fatal manifest problems the decoder skipped (for example a view action
  /// left out because its `access` value is unknown), one sentence each, for a
  /// host to log.
  /// @since 1.3.0
  std::vector<std::string> manifest_warnings;

  /// True iff the manifest's `capabilities` array declares `tag`. Declarative: a
  /// host that does not know a tag ignores it, and no tag is probed at runtime.
  /// @since 0.38.0
  [[nodiscard]] bool hasCapability(std::string_view tag) const {
    return std::find(capabilities.begin(), capabilities.end(), tag) != capabilities.end();
  }
};

/// Capability tag of the toolbox that edits the host's user-defined (Custom) topics:
/// a host keys that editor's entry points and row ownership on this declaration
/// instead of a plugin id.
/// @since 0.38.0
inline constexpr std::string_view kCustomTopicsEditorCapability = "custom_topics_editor";

/// Diagnostic for a candidate DSO that could not produce a valid descriptor.
struct PluginDiagnostic {
  std::filesystem::path path;
  std::string message;
};

/// Result of a directory scan: valid descriptors plus per-DSO diagnostics.
struct PluginScanResult {
  std::vector<PluginDescriptor> plugins;
  std::vector<PluginDiagnostic> diagnostics;
};

/// Decode a plugin's embedded manifest JSON into a descriptor, applying the
/// canonical validation both discovery paths share: `id`/`name`/`version` are
/// required non-empty strings, typed fields reject mismatched JSON types,
/// `min_sdk_required` is empty or one concrete SemVer 2.0.0 version, a
/// message parser must declare a non-empty `encoding` array, and a widget
/// plugin must declare a non-empty `widgets` array whose entries have a unique
/// non-empty `type` and a `name`. `source_path` is
/// recorded as the descriptor's dso_path (for a DSO the file path; a host
/// registering a statically linked plugin passes a synthetic label instead);
/// error strings do not embed it — callers prefix their own source context.
[[nodiscard]] Expected<PluginDescriptor> decodeManifest(
    const std::filesystem::path& source_path, PluginFamily family, std::string_view manifest_json);

/// Inspect one DSO and return its embedded plugin descriptor.
[[nodiscard]] Expected<PluginDescriptor> inspectPluginDso(const std::filesystem::path& dso_path);

/// Inspect one DSO through an already-open @p handle originating at @p dso_path.
/// The supplied shared handle remains owned by the caller and is not reopened.
[[nodiscard]] Expected<PluginDescriptor> inspectPluginDso(
    const std::shared_ptr<void>& handle, const std::filesystem::path& dso_path);

/// Recursively scan a directory for platform plugin DSOs. Invalid candidates are
/// reported in diagnostics while discovery continues.
[[nodiscard]] Expected<PluginScanResult> scanPluginDsos(const std::filesystem::path& directory);

/// Human-readable name for a plugin family.
[[nodiscard]] std::string_view toString(PluginFamily family) noexcept;

namespace detail {

/// Return the plugin families whose getter symbols are defined by @p dso_path
/// itself. Missing getters are omitted; provenance and path-identity failures
/// are returned to the caller instead of being mistaken for absent families.
[[nodiscard]] Expected<std::vector<PluginFamily>> exportedPluginFamilies(
    const std::shared_ptr<void>& handle, const std::filesystem::path& dso_path);

}  // namespace detail

}  // namespace PJ
