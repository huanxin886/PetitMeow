package com.aliothmoon.maafw.capability

import com.aliothmoon.maafw.blueprint.BlueprintConflictPolicy
import com.aliothmoon.maafw.blueprint.BlueprintContractConstants
import com.aliothmoon.maafw.blueprint.BlueprintDiffAndPlanReport
import com.aliothmoon.maafw.blueprint.BlueprintDiffService
import com.aliothmoon.maafw.blueprint.BlueprintExecutionMode
import com.aliothmoon.maafw.blueprint.BlueprintJsonCodec
import com.aliothmoon.maafw.blueprint.BlueprintMaterialCatalog
import com.aliothmoon.maafw.blueprint.BlueprintMaterialReplacer
import com.aliothmoon.maafw.blueprint.BlueprintMaterialSummaryItem
import com.aliothmoon.maafw.blueprint.BlueprintPackImportResult
import com.aliothmoon.maafw.blueprint.BlueprintPackMeta
import com.aliothmoon.maafw.blueprint.BlueprintPackSource
import com.aliothmoon.maafw.blueprint.BlueprintPackStore
import com.aliothmoon.maafw.blueprint.BlueprintPaletteMatcher
import com.aliothmoon.maafw.blueprint.BlueprintRegionExtractRequest
import com.aliothmoon.maafw.blueprint.BlueprintRegionExtractor
import com.aliothmoon.maafw.blueprint.BlueprintSitePlanner
import com.aliothmoon.maafw.blueprint.DeclarativeBlueprintSpec
import com.aliothmoon.maafw.blueprint.DeclarativeCellSpec
import com.aliothmoon.maafw.blueprint.DeclarativeLineSpec
import com.aliothmoon.maafw.blueprint.DeclarativeRectSpec
import com.aliothmoon.maafw.blueprint.GridRect
import com.aliothmoon.maafw.blueprint.PaletteDistanceMetric
import com.aliothmoon.maafw.blueprint.ProgressCounters
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import java.util.Locale

private const val BLUEPRINT_BUILD_TASK_NAME = "PetitPlanetBlueprintBuild"
private const val MAX_DECLARATIVE_ITEMS = 512

/**
 * 星球蓝图与自动建设 8 个 MCP / AI 工具（复用于本地 MCP Server 与内置 BYOK AI 助手）：
 * - `READ_ONLY` (3)：`blueprint_list_packs`, `blueprint_inspect_pack`, `blueprint_diff_and_plan`
 * - `CONFIG_WRITE` (4)：`blueprint_upsert_pack`, `blueprint_import_pack_json`, `blueprint_set_active_pack`, `blueprint_delete_pack`
 * - `VIRTUAL_DISPLAY_CONTROL` (1)：`blueprint_dispatch_build`
 */
internal fun buildBlueprintTools(platform: CapabilityPlatform): List<CapabilityTool> = listOf(
    CapabilityTool(
        name = "blueprint_list_packs",
        description = "List all stored planet blueprint packs under <piRoot>/overrides/blueprints/ with source (USER_UPLOAD or AI_MCP), island_type, cell/KEEP counts, SHA-256, and active status.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.READ_ONLY,
        inputSchema = schemaObject(
            properties = mapOf(
                "source" to propString(
                    "Optional source filter.",
                    enumValues = listOf("all", "user_upload", "ai_mcp"),
                ),
            ),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeListBlueprintPacks(platform, args) } }
        },
    ),
    CapabilityTool(
        name = "blueprint_inspect_pack",
        description = "Inspect the active or specified planet blueprint pack: coordinate contract (world-cell-v1), scope, KEEP protected zones, validation/topological order, and paginated targets.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.READ_ONLY,
        inputSchema = schemaObject(
            properties = mapOf(
                "pack_id" to propString("Optional pack_id (defaults to currently active blueprint pack)."),
                "offset" to propInt("Pagination offset into targets (0..10000, default 0).", min = 0, max = 10_000),
                "limit" to propInt("Maximum targets to return per page (1..200, default 50).", min = 1, max = 200),
                "kind" to propString("Optional target kind filter.", enumValues = listOf("all", "terrain", "object")),
                "include_raw_json" to propBool("Include full canonical shareable blueprint JSON (default false)."),
            ),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeInspectBlueprintPack(platform, args) } }
        },
    ),
    CapabilityTool(
        name = "blueprint_upsert_pack",
        description = "Create or update an AI/MCP-managed planet blueprint pack from either full blueprint_json or declarative build directives (island_type, name, keep_rects, rects, lines, cells). Automatically compiles to world-cell-v1 with defaultPolicy=KEEP and validates acyclicity.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.CONFIG_WRITE,
        inputSchema = schemaObject(
            properties = mapOf(
                "pack_id" to propString("Optional safe pack_id (alphanumeric, '.', '_', '-')."),
                "name" to propString("Human-readable blueprint pack name."),
                "island_type" to propString("Target island templateMapKey (required for declarative mode)."),
                "description" to propString("Optional short description (no UIDs or secrets)."),
                "revision" to propInt("Optional explicit positive revision number (auto-increments on update).", min = 1, max = 100_000),
                "activate" to propBool("Set this pack as the active blueprint pack after validation (default true)."),
                "blueprint_json" to propString("Optional complete world-cell-v1 blueprint JSON (mutually exclusive with declarative rects/lines/cells)."),
                "scope_rects" to propArray(
                    "Optional explicit scope rectangles [{gx, gz, width, height}]. Auto-computed from bounding box if omitted.",
                    gridRectSchema(),
                    maxItems = 64,
                ),
                "keep_rects" to propArray(
                    "Protected KEEP rectangles [{gx, gz, width, height}] (e.g. houses, teleporters, plazas) that targets must never modify.",
                    gridRectSchema(),
                    maxItems = 128,
                ),
                "rects" to propArray(
                    "Declarative rectangular targets [{id?, gx, gz, width, height, kind?, operation?, build_level?, water_present?, terrain_tag?, catalog_id?, rotation_deg?, depends_on?}].",
                    declarativeRectSchema(),
                    maxItems = MAX_DECLARATIVE_ITEMS,
                ),
                "lines" to propArray(
                    "Declarative line/path targets [{id?, from_gx, from_gz, to_gx, to_gz, line_width?, operation?, build_level?, water_present?, terrain_tag?, depends_on?}].",
                    declarativeLineSchema(),
                    maxItems = MAX_DECLARATIVE_ITEMS,
                ),
                "cells" to propArray(
                    "Declarative single-cell targets [{id?, gx, gz, kind?, operation?, build_level?, water_present?, terrain_tag?, catalog_id?, rotation_deg?, depends_on?}].",
                    declarativeCellSchema(),
                    maxItems = MAX_DECLARATIVE_ITEMS,
                ),
            ),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeUpsertBlueprintPack(platform, args) } }
        },
    ),
    CapabilityTool(
        name = "blueprint_import_pack_json",
        description = "Import and strictly validate a complete shareable world-cell-v1 blueprint JSON (rejects invalid schema, cycles, protected-zone overlap, or embedded local journal/account fields without writing to disk).",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.CONFIG_WRITE,
        inputSchema = schemaObject(
            properties = mapOf(
                "blueprint_json" to propString("Complete world-cell-v1 blueprint JSON text."),
                "name" to propString("Optional display name override."),
                "pack_id" to propString("Optional safe pack_id override."),
                "source" to propString("Pack source tag (default user_upload).", enumValues = listOf("user_upload", "ai_mcp")),
                "activate" to propBool("Activate imported pack immediately (default false)."),
                "description" to propString("Optional short description."),
            ),
            required = listOf("blueprint_json"),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeImportBlueprintPackJson(platform, args) } }
        },
    ),
    CapabilityTool(
        name = "blueprint_set_active_pack",
        description = "Switch the active planet blueprint pack used by PetitPlanetBlueprintBuild.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.CONFIG_WRITE,
        inputSchema = schemaObject(
            properties = mapOf(
                "pack_id" to propString("Safe blueprint pack_id to activate."),
            ),
            required = listOf("pack_id"),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeSetActiveBlueprintPack(platform, args) } }
        },
    ),
    CapabilityTool(
        name = "blueprint_delete_pack",
        description = "Delete a stored planet blueprint pack. If the deleted pack was active, active_pack_id is safely cleared to null.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.CONFIG_WRITE,
        inputSchema = schemaObject(
            properties = mapOf(
                "pack_id" to propString("Safe blueprint pack_id to delete."),
            ),
            required = listOf("pack_id"),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeDeleteBlueprintPack(platform, args) } }
        },
    ),
    CapabilityTool(
        name = "blueprint_diff_and_plan",
        description = "Run 3-way blueprint diff and topological batch planning on the active or specified pack: returns exact 8-state progress counters (preserving UNKNOWN in denominator), conflicts, KEEP protection audit, batch steps, and B1/B3 calibration gate status.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.READ_ONLY,
        inputSchema = schemaObject(
            properties = mapOf(
                "pack_id" to propString("Optional pack_id (defaults to active blueprint pack)."),
                "island_id" to propString("Optional cached island_id to inspect alongside the blueprint."),
                "batch_limit" to propInt("Maximum cells per planned batch (1..50, default 3).", min = 1, max = 50),
                "conflict_policy" to propString(
                    "Conflict/unknown handling policy (default pause_on_any).",
                    enumValues = listOf("pause_on_any", "skip_unknown_safe_only"),
                ),
                "verify_island_match" to propBool("Enforce strict island/template binding check (default true)."),
            ),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeBlueprintDiffAndPlan(platform, args) } }
        },
    ),
    CapabilityTool(
        name = "blueprint_dispatch_build",
        description = "Validate the active/specified blueprint pack against conflicts, KEEP zones, and B1/B3 calibration gates, then dispatch PetitPlanetBlueprintBuild (defaults to read-only dry_run).",
        category = ToolCategory.RUNTIME_EXECUTION,
        tier = PermissionTier.VIRTUAL_DISPLAY_CONTROL,
        inputSchema = schemaObject(
            properties = mapOf(
                "pack_id" to propString("Optional pack_id (defaults to currently active blueprint pack)."),
                "execution_mode" to propString(
                    "Execution mode (default dry_run). verified_batch requires passing B1/B3 calibration gate, or explicit verify_island_match=false with conflict_policy='skip_unknown_safe_only' to delegate real-time visual calibration to the native L3 runner.",
                    enumValues = listOf("dry_run", "verified_batch"),
                ),
                "batch_limit" to propInt("Max cells per batch (1..10, default 3).", min = 1, max = 10),
                "conflict_policy" to propString(
                    "Conflict/unknown handling policy (default pause_on_any).",
                    enumValues = listOf("pause_on_any", "skip_unknown_safe_only"),
                ),
                "verify_island_match" to propBool("Enforce island/template match (default true)."),
                "island_id" to propString("Optional cached island_id."),
                "navigate_to_target" to propBool("Navigate player via cached island map to the blueprint's target (gx, gz) position before entering Planet Build (default true)."),
                "require_map_navigation" to propBool("Fail closed with zero taps if cached island map navigation is unavailable instead of falling back to current viewport (default false)."),
                "nav_timeout_s" to propInt("Max seconds for cached-map navigation to target position (15..600, default 150).", min = 15, max = 600),
                "map_checkpoint_density" to propString("Map reprobe density during cross-island walk (default medium).", enumValues = listOf("low", "medium", "high")),
                "auto_jump" to propBool("Allow jumping 1-tier steps during navigation (default true)."),
                "max_cells_per_session" to propInt("Optional session cell cap (0..2000; 0 defaults to batch_limit*9 for backward compatibility). Use e.g. 200 for large multi-pan Perler-bead mosaics.", min = 0, max = 2000),
                "timeout_seconds" to propInt("Execution timeout in seconds (10..7200, default 1800).", min = 10, max = 7200),
            ),
        ),
        execute = { _, args -> catchingArgs { executeBlueprintDispatchBuild(platform, args) } },
    ),
    CapabilityTool(
        name = "blueprint_list_materials",
        description = "List all 29 supported planet road paving materials and 15 white-line stamp patterns with matching RGB, daylight preview RGB, color group, CSV code, and optional color_group filter.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.READ_ONLY,
        inputSchema = schemaObject(
            properties = mapOf(
                "color_group" to propString("Optional color group filter (e.g. sand, earth, red, green, stone, dark)."),
                "query" to propString("Optional substring match against Chinese/English name, ID, or alias."),
            ),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeListBlueprintMaterials(platform, args) } }
        },
    ),
    CapabilityTool(
        name = "blueprint_replace_material",
        description = "One-click replace paving materials inside a stored blueprint pack: replace a single material (from_material -> to_material), an entire color_group, or auto-map all unsupported materials to the closest unlocked materials using CIELAB DE2000 or tileArt RGB. Respects protected KEEP zones and automatically repacks 3x3 brushes.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.CONFIG_WRITE,
        inputSchema = schemaObject(
            properties = mapOf(
                "pack_id" to propString("Target blueprint pack_id (defaults to active pack)."),
                "from_material" to propString("Source material ID, name, or alias to replace."),
                "from_color_group" to propString("Optional source color group to batch-replace (alternative to from_material)."),
                "to_material" to propString("Destination material ID, name, or alias (omit or pass clear=true to erase)."),
                "clear" to propBool("Set true to remove matched material cells instead of replacing with to_material."),
                "unlocked_materials" to propArray(
                    "Optional list of unlocked material IDs/names: automatically maps every other material in the pack to the visually closest unlocked material.",
                    propString("Material ID or name."),
                    maxItems = 64,
                ),
                "metric" to propString("Color distance metric for auto-mapping (default de2000).", enumValues = listOf("de2000", "tileart_rgb")),
                "selection_rect" to gridRectSchema(),
                "respect_protected" to propBool("Skip KEEP protected zones (default true)."),
                "recompile_3x3" to propBool("Automatically repack contiguous same-material cells into 3x3 brushes (default true)."),
            ),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeReplaceBlueprintMaterial(platform, args) } }
        },
    ),
    CapabilityTool(
        name = "blueprint_import_road_plan",
        description = "Import a PC island-roads-v1 JSON or tileArt CSV road pattern, compile it with optimal 3x3 brush packing to world-cell-v1 at (anchor_gx, anchor_gz), and store it as a blueprint pack.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.CONFIG_WRITE,
        inputSchema = schemaObject(
            properties = mapOf(
                "raw_text" to propString("Raw island-roads-v1 JSON or tileArt CSV content."),
                "name" to propString("Human-readable pack name."),
                "pack_id" to propString("Optional safe pack_id."),
                "island_type" to propString("Target island templateMapKey (default default_island)."),
                "anchor_gx" to propInt("Top-left anchor world-cell X (default 400)."),
                "anchor_gz" to propInt("Top-left anchor world-cell Z (default 200)."),
                "build_level" to propInt("Target build elevation layer 0..10 (default 1).", min = 0, max = 10),
                "pack_3x3" to propBool("Pack contiguous same-material cells into 3x3 brushes (default true)."),
                "activate" to propBool("Activate imported pack immediately (default true)."),
            ),
            required = listOf("raw_text", "name"),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeImportRoadPlan(platform, args) } }
        },
    ),
    CapabilityTool(
        name = "blueprint_set_position",
        description = "Move/reanchor a stored blueprint pack to specified world-cell-v1 coordinates (anchor_gx, anchor_gz) using top_left or center alignment, shifting targets, scope, and protectedZones atomically.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.CONFIG_WRITE,
        inputSchema = schemaObject(
            properties = mapOf(
                "pack_id" to propString("Target blueprint pack_id (defaults to active pack)."),
                "anchor_gx" to propInt("Destination world-cell X coordinate."),
                "anchor_gz" to propInt("Destination world-cell Z coordinate."),
                "anchor_mode" to propString("Anchor alignment mode: top_left (default) or center.", enumValues = listOf("top_left", "center")),
            ),
            required = listOf("anchor_gx", "anchor_gz"),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeSetBlueprintPosition(platform, args) } }
        },
    ),
    CapabilityTool(
        name = "blueprint_auto_plan_site",
        description = "Automatically scan the cached island BPP terrain/elevation/walkability grid to find optimal flat open build sites (e.g. top_right / north_east) and foundation leveling reports for a blueprint pack, optionally moving the pack to the #1 site.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.CONFIG_WRITE,
        inputSchema = schemaObject(
            properties = mapOf(
                "pack_id" to propString("Target blueprint pack_id (defaults to active pack)."),
                "island_id" to propString("Optional cached island_id (defaults to latest cached island)."),
                "quadrant" to propString(
                    "Preferred map region (default top_right).",
                    enumValues = listOf("top_right", "north_east", "top_left", "north_west", "south_east", "south_west", "center", "any"),
                ),
                "margin_cells" to propInt("Clearance buffer around blueprint in cells (0..8, default 2).", min = 0, max = 8),
                "top_k" to propInt("Number of non-overlapping candidate sites to return (1..10, default 3).", min = 1, max = 10),
                "apply" to propBool("Set true to immediately move the blueprint pack to the #1 optimal site (default false)."),
            ),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeAutoPlanBlueprintSite(platform, args) } }
        },
    ),
    CapabilityTool(
        name = "blueprint_extract_region",
        description = "Extract a 1:1 multi-layer planet blueprint (elevation, water, road material, and oriented white-line stamps) from live game UBLK cache or cached island BPP terrain inside [source_min_gx..source_max_gx, source_min_gz..source_max_gz], optionally shifting to (target_gx, target_gz) or auto-planning to an open flat plateau via BlueprintSitePlanner.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.CONFIG_WRITE,
        inputSchema = schemaObject(
            properties = mapOf(
                "source_min_gx" to propInt("Source bounding box minimum world-cell X (e.g. 352 for left fishing pond)."),
                "source_max_gx" to propInt("Source bounding box maximum world-cell X (e.g. 383 for left fishing pond)."),
                "source_min_gz" to propInt("Source bounding box minimum world-cell Z (e.g. 256 for left fishing pond)."),
                "source_max_gz" to propInt("Source bounding box maximum world-cell Z (e.g. 287 for left fishing pond)."),
                "name" to propString("Human-readable blueprint pack name."),
                "pack_id" to propString("Optional safe pack_id."),
                "island_type" to propString("Target island templateMapKey (default default_island)."),
                "island_id" to propString("Optional cached island_id."),
                "ublk_path" to propString("Optional explicit UBLK file path (auto-discovers latest SceneUgcCache or snapshot UBLK when omitted)."),
                "target_gx" to propInt("Optional destination top-left world-cell X (mutually exclusive with auto_plan_quadrant)."),
                "target_gz" to propInt("Optional destination top-left world-cell Z (mutually exclusive with auto_plan_quadrant)."),
                "auto_plan_quadrant" to propString(
                    "Optional quadrant for automatic flat site placement via BlueprintSitePlanner (e.g. top_right, north_east, center, any).",
                    enumValues = listOf("top_right", "north_east", "top_left", "north_west", "south_east", "south_west", "center", "any"),
                ),
                "margin_cells" to propInt("Clearance margin in cells for auto_plan_quadrant (0..8, default 2).", min = 0, max = 8),
                "baseline_elevation" to propInt("Optional baseline ground elevation layer (0..4; defaults to auto-planned site layer or 2).", min = 0, max = 4),
                "include_elevation" to propBool("Extract terrain elevation layer (default true)."),
                "include_water" to propBool("Extract river/water cells (default true)."),
                "include_roads" to propBool("Extract road paving materials (default true)."),
                "include_stamps" to propBool("Extract oriented white-line stamps (default true)."),
                "omit_baseline_flat" to propBool("Omit plain unpaved dry cells matching baseline_elevation (default true)."),
                "pack_3x3" to propBool("Pack contiguous identical non-stamped cells into 3x3 brushes (default true)."),
                "activate" to propBool("Activate extracted pack immediately (default true)."),
            ),
            required = listOf("source_min_gx", "source_max_gx", "source_min_gz", "source_max_gz", "name"),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) { catchingArgs { executeExtractBlueprintRegion(platform, args) } }
        },
    ),
)

/** 构造只读 MCP Resource `petitmeow://blueprints/active` 的 JSON 载荷。 */
internal fun buildActiveBlueprintResourceJson(platform: CapabilityPlatform): JsonObject {
    val piRoot = platform.piRootOrNull()
    if (piRoot == null) {
        return buildJsonObject {
            put("ready", false)
            put("active_pack_id", JsonNull)
            put("active_pack", JsonNull)
            put("pack_count", 0)
            put("packs", buildJsonArray {})
        }
    }
    val store = BlueprintPackStore(piRoot)
    val index = store.loadIndex()
    val active = store.getActivePack()
    return buildJsonObject {
        put("ready", true)
        put("storage_dir", BlueprintPackStore.BLUEPRINTS_DIR_RELATIVE)
        put("active_pack_id", active?.meta?.packId?.let(::JsonPrimitive) ?: JsonNull)
        put("pack_count", index.packs.size)
        if (active != null) {
            put(
                "active_pack",
                buildJsonObject {
                    put("meta", packMetaJson(active.meta, isActive = true))
                    put("valid", active.validation.valid)
                    put("coordinate_version", active.document.coordinateVersion)
                    put("meters_per_cell", active.document.metersPerCell)
                    put("default_policy", active.document.defaultPolicy)
                    put("scope", rectsJson(active.document.scope))
                    put("protected_zones", rectsJson(active.document.protectedZones))
                    put("target_count", active.document.targets.size)
                },
            )
        } else {
            put("active_pack", JsonNull)
        }
        put(
            "packs",
            buildJsonArray {
                for (meta in store.listPacks()) {
                    add(packMetaJson(meta, isActive = meta.packId == active?.meta?.packId))
                }
            },
        )
    }
}

private fun executeListBlueprintPacks(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val sourceArg = args.optString("source")?.lowercase(Locale.ROOT) ?: "all"
    val sourceFilter = when (sourceArg) {
        "all" -> null
        "user_upload" -> BlueprintPackSource.USER_UPLOAD
        "ai_mcp" -> BlueprintPackSource.AI_MCP
        else -> throw IllegalArgumentException("Invalid source filter '$sourceArg'; expected all, user_upload, or ai_mcp")
    }
    val store = BlueprintPackStore(piRoot)
    val activeId = store.getActivePackId()
    val packs = store.listPacks(sourceFilter)
    return CapabilityResult.Success(
        buildJsonObject {
            put("storage_dir", BlueprintPackStore.BLUEPRINTS_DIR_RELATIVE)
            put("active_pack_id", activeId?.let(::JsonPrimitive) ?: JsonNull)
            put("source_filter", sourceArg)
            put("count", packs.size)
            put(
                "packs",
                buildJsonArray {
                    for (meta in packs) {
                        add(packMetaJson(meta, isActive = meta.packId == activeId))
                    }
                },
            )
        },
    )
}

private fun executeInspectBlueprintPack(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val store = BlueprintPackStore(piRoot)
    val activeId = store.getActivePackId()
    val packId = args.optString("pack_id") ?: activeId
        ?: return CapabilityResult.Failure("no_active_pack", "No active blueprint pack is set; specify pack_id or activate a pack first.")
    require(BlueprintPackStore.isSafePackId(packId)) { "Unsafe pack_id rejected: $packId" }

    val loaded = store.loadPack(packId)
        ?: return CapabilityResult.Failure("not_found", "Blueprint pack not found or unreadable: $packId")
    val offset = (args.optInt("offset", 0) ?: 0).coerceIn(0, 10_000)
    val limit = (args.optInt("limit", 50) ?: 50).coerceIn(1, 200)
    val kindFilter = (args.optString("kind") ?: "all").lowercase(Locale.ROOT)
    require(kindFilter in setOf("all", "terrain", "object")) {
        "Invalid kind filter '$kindFilter'; expected all, terrain, or object"
    }
    val includeRawJson = args.optBool("include_raw_json", false)

    val doc = loaded.document
    val filteredTargets = if (kindFilter == "all") doc.targets else doc.targets.filter { it.kind == kindFilter }
    val pageTargets = filteredTargets.drop(offset).take(limit)

    return CapabilityResult.Success(
        buildJsonObject {
            put("meta", packMetaJson(loaded.meta, isActive = loaded.meta.packId == activeId))
            put("active", loaded.meta.packId == activeId)
            put(
                "contract",
                buildJsonObject {
                    put("schema_version", doc.schemaVersion)
                    put("blueprint_id", doc.blueprintId)
                    put("revision", doc.revision)
                    put("template_map_key", doc.templateMapKey)
                    put("coordinate_version", doc.coordinateVersion)
                    put("meters_per_cell", doc.metersPerCell)
                    put("default_policy", doc.defaultPolicy)
                },
            )
            put("scope", rectsJson(doc.scope))
            put("protected_zones", rectsJson(doc.protectedZones))
            put(
                "validation",
                buildJsonObject {
                    put("valid", loaded.validation.valid)
                    put("issue_count", loaded.validation.issues.size)
                    put(
                        "issues",
                        buildJsonArray {
                            for (issue in loaded.validation.issues) {
                                add(
                                    buildJsonObject {
                                        put("code", issue.code.name)
                                        put("message", issue.message)
                                        if (issue.targetId != null) put("target_id", issue.targetId)
                                    },
                                )
                            }
                        },
                    )
                    put("topological_order", stringJsonArray(loaded.validation.topologicalOrder))
                },
            )
            put("total_targets", doc.targets.size)
            put("filtered_targets", filteredTargets.size)
            put("offset", offset)
            put("limit", limit)
            put(
                "targets",
                buildJsonArray {
                    for (t in pageTargets) {
                        add(
                            buildJsonObject {
                                put("id", t.id)
                                put("kind", t.kind)
                                put("gx", t.gx)
                                put("gz", t.gz)
                                put("width", t.width)
                                put("height", t.height)
                                put("cell_count", t.footprintCells().size)
                                put("depends_on", stringJsonArray(t.dependsOn))
                                put(
                                    "set",
                                    buildJsonObject {
                                        t.set.buildLevel?.let { put("build_level", it) }
                                        t.set.waterPresent?.let { put("water_present", it) }
                                        t.set.terrainTag?.let { put("terrain_tag", it) }
                                        t.set.catalogId?.let { put("catalog_id", it) }
                                        t.set.rotationDeg?.let { put("rotation_deg", it) }
                                        t.set.extraAttributes?.takeIf { it.isNotEmpty() }?.let { extra ->
                                            put(
                                                "extra_attributes",
                                                buildJsonObject {
                                                    for ((k, v) in extra) put(k, v)
                                                },
                                            )
                                        }
                                    },
                                )
                            },
                        )
                    }
                },
            )
            if (includeRawJson) {
                put("raw_json", BlueprintJsonCodec.encodeBlueprint(doc, pretty = false))
            }
        },
    )
}

private fun executeUpsertBlueprintPack(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val store = BlueprintPackStore(piRoot)
    val packId = args.optString("pack_id")
    val name = args.optString("name")
    val description = args.optString("description") ?: ""
    val activate = args.optBool("activate", true)
    val rawJson = args.optString("blueprint_json")

    val hasDeclarative = args["rects"] != null || args["lines"] != null || args["cells"] != null || args["keep_rects"] != null
    if (rawJson != null) {
        require(!hasDeclarative) {
            "Specify either blueprint_json or declarative directives (rects/lines/cells/keep_rects), not both."
        }
        val result = store.importJson(
            rawJson = rawJson,
            name = name,
            source = BlueprintPackSource.AI_MCP,
            packIdOverride = packId,
            activate = activate,
            description = description,
        )
        return mapImportResult(result)
    }

    val islandType = args.reqString("island_type")
    val resolvedName = name ?: packId ?: "${islandType}_blueprint"
    val revision = args.optInt("revision")
    val scopeRects = parseGridRectList(args, "scope_rects")
    val keepRects = parseGridRectList(args, "keep_rects")
    val rects = parseDeclarativeRects(args)
    val lines = parseDeclarativeLines(args)
    val cells = parseDeclarativeCells(args)

    val spec = DeclarativeBlueprintSpec(
        packId = packId,
        name = resolvedName,
        islandType = islandType,
        description = description,
        revision = revision,
        scopeRects = scopeRects,
        keepRects = keepRects,
        rects = rects,
        lines = lines,
        cells = cells,
    )
    return mapImportResult(store.upsertDeclarativePack(spec, source = BlueprintPackSource.AI_MCP, activate = activate))
}

private fun executeImportBlueprintPackJson(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val rawJson = args.reqRawString("blueprint_json")
    val name = args.optString("name")
    val packId = args.optString("pack_id")
    val description = args.optString("description") ?: ""
    val activate = args.optBool("activate", false)
    val sourceStr = (args.optString("source") ?: "user_upload").lowercase(Locale.ROOT)
    val source = when (sourceStr) {
        "user_upload" -> BlueprintPackSource.USER_UPLOAD
        "ai_mcp" -> BlueprintPackSource.AI_MCP
        else -> throw IllegalArgumentException("Invalid source '$sourceStr'; expected user_upload or ai_mcp")
    }
    val store = BlueprintPackStore(piRoot)
    return mapImportResult(
        store.importJson(
            rawJson = rawJson,
            name = name,
            source = source,
            packIdOverride = packId,
            activate = activate,
            description = description,
        ),
    )
}

private fun executeSetActiveBlueprintPack(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val packId = args.reqString("pack_id")
    val store = BlueprintPackStore(piRoot)
    return store.setActivePack(packId).fold(
        onSuccess = { meta ->
            CapabilityResult.Success(
                buildJsonObject {
                    put("active_pack_id", meta.packId)
                    put("meta", packMetaJson(meta, isActive = true))
                },
            )
        },
        onFailure = { err ->
            when (err) {
                is NoSuchElementException -> CapabilityResult.Failure("not_found", err.message ?: "Blueprint pack not found.")
                is IllegalArgumentException -> invalidArg(err.message ?: "Invalid pack_id.")
                else -> CapabilityResult.Failure("activation_failed", err.message ?: "Failed to activate blueprint pack.")
            }
        },
    )
}

private fun executeDeleteBlueprintPack(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val packId = args.reqString("pack_id")
    val store = BlueprintPackStore(piRoot)
    return store.deletePack(packId).fold(
        onSuccess = { deleted ->
            CapabilityResult.Success(
                buildJsonObject {
                    put("deleted", true)
                    put("pack_id", deleted.packId)
                    put("was_active", deleted.wasActive)
                    put("new_active_pack_id", deleted.newActivePackId?.let(::JsonPrimitive) ?: JsonNull)
                },
            )
        },
        onFailure = { err ->
            when (err) {
                is NoSuchElementException -> CapabilityResult.Failure("not_found", err.message ?: "Blueprint pack not found.")
                is IllegalArgumentException -> invalidArg(err.message ?: "Invalid pack_id.")
                else -> CapabilityResult.Failure("delete_failed", err.message ?: "Failed to delete blueprint pack.")
            }
        },
    )
}

private fun executeBlueprintDiffAndPlan(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val packId = args.optString("pack_id")
    val islandId = args.optString("island_id")
    val batchLimit = (args.optInt("batch_limit", BlueprintDiffService.DEFAULT_BATCH_LIMIT)
        ?: BlueprintDiffService.DEFAULT_BATCH_LIMIT).coerceIn(1, 50)
    val policy = BlueprintConflictPolicy.parseOrThrow(args.optString("conflict_policy"))
    val verifyIslandMatch = args.optBool("verify_island_match", true)

    val service = BlueprintDiffService(piRoot)
    val report = service.evaluate(
        packId = packId,
        islandId = islandId,
        batchLimit = batchLimit,
        conflictPolicy = policy,
        verifyIslandMatch = verifyIslandMatch,
    ).getOrElse { err ->
        return when (err) {
            is NoSuchElementException -> CapabilityResult.Failure("not_found", err.message ?: "Blueprint pack not found.")
            is IllegalStateException -> CapabilityResult.Failure("no_active_pack", err.message ?: "No active blueprint pack.")
            is IllegalArgumentException -> invalidArg(err.message ?: "Invalid argument.")
            else -> CapabilityResult.Failure("diff_failed", err.message ?: "Failed to compute blueprint diff.")
        }
    }
    return CapabilityResult.Success(diffReportJson(report))
}

private suspend fun executeBlueprintDispatchBuild(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val store = BlueprintPackStore(piRoot)
    val packId = args.optString("pack_id") ?: store.getActivePackId()
        ?: return CapabilityResult.Failure("no_active_pack", "No active blueprint pack is set; upload or create a pack first.")
    require(BlueprintPackStore.isSafePackId(packId)) { "Unsafe pack_id rejected: $packId" }

    val loaded = store.loadPack(packId)
        ?: return CapabilityResult.Failure("not_found", "Blueprint pack not found or unreadable: $packId")
    if (!loaded.validation.valid) {
        return CapabilityResult.Failure(
            code = "blueprint_invalid",
            message = "Blueprint pack '$packId' failed validation: " +
                loaded.validation.issues.joinToString("; ") { "${it.code}:${it.message}" },
        )
    }

    val executionMode = BlueprintExecutionMode.parseOrThrow(args.optString("execution_mode"))
    val batchLimit = (args.optInt("batch_limit", BlueprintDiffService.DEFAULT_BATCH_LIMIT)
        ?: BlueprintDiffService.DEFAULT_BATCH_LIMIT).coerceIn(1, 10)
    val conflictPolicy = BlueprintConflictPolicy.parseOrThrow(args.optString("conflict_policy"))
    val verifyIslandMatch = args.optBool("verify_island_match", true)
    val islandId = args.optString("island_id")
    val navigateToTarget = args.optBool("navigate_to_target", true)
    val requireMapNavigation = args.optBool("require_map_navigation", false)
    val navTimeoutS = (args.optInt("nav_timeout_s", 150) ?: 150).coerceIn(15, 600)
    val mapCheckpointDensity = args.optString("map_checkpoint_density")?.lowercase()
        ?.takeIf { it in setOf("low", "medium", "high") } ?: "medium"
    val autoJump = args.optBool("auto_jump", true)
    val maxCellsPerSession = (args.optInt("max_cells_per_session", 0) ?: 0).coerceIn(0, 2000)
    val timeoutSeconds = (args.optInt("timeout_seconds", 1800) ?: 1800).coerceIn(10, 7200)

    val diffReport = withContext(Dispatchers.IO) {
        BlueprintDiffService(piRoot).evaluate(
            packId = packId,
            islandId = islandId,
            batchLimit = batchLimit,
            conflictPolicy = conflictPolicy,
            verifyIslandMatch = verifyIslandMatch,
        )
    }.getOrElse { err ->
        return CapabilityResult.Failure("diff_failed", err.message ?: "Failed to evaluate blueprint diff before dispatch.")
    }

    if (diffReport.conflicts.isNotEmpty() || !diffReport.protectedZonesIntact || diffReport.hasUnconfirmedJournalEntries) {
        return CapabilityResult.Failure(
            code = "blueprint_conflict_blocked",
            message = "Dispatch blocked by safety checks (conflicts=${diffReport.conflicts.size}, " +
                "protected_zones_intact=${diffReport.protectedZonesIntact}, " +
                "unconfirmed_journal=${diffReport.hasUnconfirmedJournalEntries}): " +
                diffReport.pauseReasons.joinToString("; "),
        )
    }

    val allowLiveVisualCalibrationHandoff =
        executionMode == BlueprintExecutionMode.VERIFIED_BATCH &&
            !verifyIslandMatch &&
            conflictPolicy == BlueprintConflictPolicy.SKIP_UNKNOWN_SAFE_ONLY &&
            diffReport.conflicts.isEmpty() &&
            diffReport.protectedZonesIntact &&
            !diffReport.hasUnconfirmedJournalEntries

    if (executionMode == BlueprintExecutionMode.VERIFIED_BATCH &&
        !diffReport.calibrationGate.liveWriteAllowed &&
        !allowLiveVisualCalibrationHandoff
    ) {
        return CapabilityResult.Failure(
            code = "calibration_gate_blocked",
            message = "verified_batch live placement is blocked by safety/calibration gate (${diffReport.calibrationGate.status}). " +
                "Requirements: ${diffReport.calibrationGate.requirements.joinToString(" ")} " +
                "Use execution_mode='dry_run' for safe read-only diff and planning, or explicitly pass " +
                "verify_island_match=false with conflict_policy='skip_unknown_safe_only' to delegate real-time visual calibration to the native L3 runner.",
        )
    }

    val paramOverride = buildJsonObject {
        put(
            BLUEPRINT_BUILD_TASK_NAME,
            buildJsonObject {
                put(
                    "custom_action_param",
                    buildJsonObject {
                        put("blueprint_source", "active_pack")
                        put("pack_id", packId)
                        put("execution_mode", executionMode.wireValue)
                        put("batch_limit", batchLimit)
                        put("conflict_policy", conflictPolicy.wireValue)
                        put("verify_island_match", verifyIslandMatch)
                        put("navigate_to_target", navigateToTarget)
                        put("require_map_navigation", requireMapNavigation)
                        put("nav_timeout_s", navTimeoutS)
                        put("map_checkpoint_density", mapCheckpointDensity)
                        put("auto_jump", autoJump)
                        if (maxCellsPerSession > 0) {
                            put("max_cells_per_session", maxCellsPerSession)
                        }
                        if (!islandId.isNullOrBlank()) {
                            put("island_id", islandId)
                        }
                    },
                )
            },
        )
    }

    val startArgs = buildJsonObject {
        put("task", BLUEPRINT_BUILD_TASK_NAME)
        put("use_saved_config", true)
        put("param_override", paramOverride)
        put("timeout_seconds", timeoutSeconds)
    }

    return when (val startResult = executeStartTask(platform, startArgs)) {
        is CapabilityResult.Failure -> startResult
        is CapabilityResult.Success -> CapabilityResult.Success(
            buildJsonObject {
                put("dispatched", true)
                put("task", BLUEPRINT_BUILD_TASK_NAME)
                put("execution_id", startResult.data["execution_id"] ?: JsonNull)
                put("pack_id", packId)
                put("pack_name", loaded.meta.name)
                put("island_type", loaded.meta.islandType)
                put("execution_mode", executionMode.wireValue)
                put("batch_limit", batchLimit)
                put("conflict_policy", conflictPolicy.wireValue)
                put("verify_island_match", verifyIslandMatch)
                put("snapshot_status", diffReport.snapshotStatus)
                put("progress", progressCountersJson(diffReport.combinedProgress))
                put("calibration_gate", calibrationGateJson(diffReport))
                put("live_visual_calibration_handoff", allowLiveVisualCalibrationHandoff)
                put("navigate_to_target", navigateToTarget)
                put("require_map_navigation", requireMapNavigation)
                if (executionMode == BlueprintExecutionMode.DRY_RUN) {
                    put("safety_notice", "Dispatched in read-only dry_run mode; no live placement taps will be performed.")
                } else if (allowLiveVisualCalibrationHandoff && !diffReport.calibrationGate.liveWriteAllowed) {
                    put(
                        "safety_notice",
                        "Delegated to native L3 real-time visual calibration & road placement gate (verify_island_match=false, conflict_policy=skip_unknown_safe_only).",
                    )
                }
            },
        )
    }
}

private fun mapImportResult(result: BlueprintPackImportResult): CapabilityResult = when (result) {
    is BlueprintPackImportResult.Success -> CapabilityResult.Success(
        buildJsonObject {
            put("pack_id", result.meta.packId)
            put("activated", result.activated)
            put("valid", result.validation.valid)
            put("meta", packMetaJson(result.meta, isActive = result.activated))
            put("topological_order", stringJsonArray(result.validation.topologicalOrder))
        },
    )

    is BlueprintPackImportResult.Failure -> CapabilityResult.Failure(
        code = result.code,
        message = result.message,
    )
}

private fun packMetaJson(meta: BlueprintPackMeta, isActive: Boolean): JsonObject = buildJsonObject {
    put("pack_id", meta.packId)
    put("name", meta.name)
    put("source", meta.source.name)
    put("island_type", meta.islandType)
    put("blueprint_id", meta.blueprintId)
    put("revision", meta.revision)
    put("coordinate_version", meta.coordinateVersion)
    put("target_count", meta.targetCount)
    put("cell_count", meta.cellCount)
    put("protected_cell_count", meta.protectedCellCount)
    put("sha256", meta.sha256)
    put("created_at_ms", meta.createdAtMs)
    put("updated_at_ms", meta.updatedAtMs)
    if (meta.description.isNotEmpty()) put("description", meta.description)
    put("active", isActive)
}

private fun progressCountersJson(c: ProgressCounters): JsonObject = buildJsonObject {
    put("total_targets", c.totalTargets)
    put("already_present", c.alreadyPresentCount)
    put("verified", c.verifiedCount)
    put("pending", c.pendingCount)
    put("unknown", c.unknownCount)
    put("waiting_sync", c.waitingSyncCount)
    put("blocked", c.blockedCount)
    put("misplaced", c.misplacedCount)
    put("conflict", c.conflictCount)
    put("satisfied", c.satisfiedCount)
    put("satisfaction_rate", round4(c.satisfactionRate))
}

private fun calibrationGateJson(report: BlueprintDiffAndPlanReport): JsonObject = buildJsonObject {
    put("status", report.calibrationGate.status)
    put("passed", report.calibrationGate.passed)
    put("dry_run_allowed", report.calibrationGate.dryRunAllowed)
    put("live_write_allowed", report.calibrationGate.liveWriteAllowed)
    put("checked_profiles", stringJsonArray(report.calibrationGate.checkedProfiles))
    put("requirements", stringJsonArray(report.calibrationGate.requirements))
}

private fun diffReportJson(report: BlueprintDiffAndPlanReport): JsonObject = buildJsonObject {
    put("pack", packMetaJson(report.packMeta, isActive = true))
    put("snapshot_status", report.snapshotStatus)
    report.cachedIsland?.let { island ->
        put(
            "cached_island",
            buildJsonObject {
                put("island_id", island.islandId)
                put("display_name", island.displayName)
                put("object_count", island.objectCount)
                put("tree_count", island.treeCount)
                put("has_panorama", island.hasPanorama)
                put("has_world_snapshot_file", island.hasWorldSnapshotFile)
            },
        )
    }
    put("conflict_policy", report.conflictPolicy.wireValue)
    put("batch_limit", report.batchLimit)
    put("verify_island_match", report.verifyIslandMatch)
    put("execution_paused", report.executionPaused)
    put("pause_reasons", stringJsonArray(report.pauseReasons))
    put("warnings", stringJsonArray(report.warnings))
    put("failure_categories", stringJsonArray(report.failureCategories.map { it.name }))
    put("progress", progressCountersJson(report.combinedProgress))
    put("terrain_progress", progressCountersJson(report.terrainProgress))
    put("object_progress", progressCountersJson(report.objectProgress))
    put(
        "protected_zone_check",
        buildJsonObject {
            put("zone_count", report.protectedZoneCount)
            put("protected_cell_count", report.protectedCellCount)
            put("intact", report.protectedZonesIntact)
            put("default_policy", BlueprintContractConstants.DEFAULT_POLICY_KEEP)
        },
    )
    put("has_unconfirmed_journal_entries", report.hasUnconfirmedJournalEntries)
    put("conflict_count", report.conflicts.size)
    put(
        "conflicts",
        buildJsonArray {
            for (conflict in report.conflicts) {
                add(
                    buildJsonObject {
                        put("kind", conflict.kind.name)
                        put("gx", conflict.cell.gx)
                        put("gz", conflict.cell.gz)
                        if (conflict.targetId != null) put("target_id", conflict.targetId)
                        put("before", conflict.beforeSummary)
                        put("after", conflict.afterSummary)
                        put("reason", conflict.reason)
                    },
                )
            }
        },
    )
    put("topological_order", stringJsonArray(report.topologicalOrder))
    put("skipped_unknown_targets", stringJsonArray(report.skippedUnknownTargetIds))
    put("batch_count", report.plannedBatches.size)
    put(
        "batches",
        buildJsonArray {
            for (batch in report.plannedBatches) {
                add(
                    buildJsonObject {
                        put("batch_index", batch.batchIndex)
                        put("cell_count", batch.cellCount)
                        put("target_ids", stringJsonArray(batch.targetIds))
                        put(
                            "cells",
                            buildJsonArray {
                                for (c in batch.cells) {
                                    add(buildJsonObject { put("gx", c.gx); put("gz", c.gz) })
                                }
                            },
                        )
                    },
                )
            }
        },
    )
    put("calibration_gate", calibrationGateJson(report))
}

private fun rectsJson(rects: List<GridRect>): JsonArray = buildJsonArray {
    for (r in rects) {
        add(
            buildJsonObject {
                put("gx", r.gx)
                put("gz", r.gz)
                put("width", r.width)
                put("height", r.height)
            },
        )
    }
}

private fun stringJsonArray(items: Iterable<String>): JsonArray = buildJsonArray {
    for (item in items) add(JsonPrimitive(item))
}

private fun parseGridRectList(args: JsonObject, key: String): List<GridRect> {
    val el = args[key] ?: return emptyList()
    if (el is JsonNull) return emptyList()
    val arr = el as? JsonArray ?: throw IllegalArgumentException("Argument '$key' must be an array of rectangles")
    return arr.mapIndexed { idx, item ->
        val obj = item as? JsonObject ?: throw IllegalArgumentException("Argument '$key[$idx]' must be an object")
        GridRect(
            gx = obj.reqInt("gx"),
            gz = obj.reqInt("gz"),
            width = obj.reqInt("width"),
            height = obj.reqInt("height"),
        )
    }
}

private fun parseExtraAttributes(obj: JsonObject): Map<String, String> {
    val extra = obj.optObject("extra_attributes") ?: return emptyMap()
    val out = LinkedHashMap<String, String>(extra.size)
    for ((k, v) in extra) {
        val prim = v as? JsonPrimitive ?: throw IllegalArgumentException("extra_attributes.$k must be a primitive string")
        out[k] = prim.content
    }
    return out
}

private fun parseDeclarativeRects(args: JsonObject): List<DeclarativeRectSpec> {
    val el = args["rects"] ?: return emptyList()
    if (el is JsonNull) return emptyList()
    val arr = el as? JsonArray ?: throw IllegalArgumentException("Argument 'rects' must be an array")
    require(arr.size <= MAX_DECLARATIVE_ITEMS) { "Argument 'rects' exceeds limit ($MAX_DECLARATIVE_ITEMS)" }
    return arr.mapIndexed { idx, item ->
        val obj = item as? JsonObject ?: throw IllegalArgumentException("Argument 'rects[$idx]' must be an object")
        DeclarativeRectSpec(
            id = obj.optString("id"),
            gx = obj.reqInt("gx"),
            gz = obj.reqInt("gz"),
            width = obj.reqInt("width"),
            height = obj.reqInt("height"),
            kind = obj.optString("kind"),
            operation = obj.optString("operation"),
            buildLevel = obj.optInt("build_level"),
            waterPresent = obj.optNullableBool("water_present"),
            terrainTag = obj.optString("terrain_tag"),
            catalogId = obj.optString("catalog_id"),
            rotationDeg = obj.optInt("rotation_deg"),
            materialId = obj.optString("material_id"),
            colorId = obj.optString("color_id"),
            stampId = obj.optString("stamp_id"),
            brushSize = obj.optInt("brush_size"),
            dependsOn = obj.optStringList("depends_on").orEmpty(),
            extraAttributes = parseExtraAttributes(obj),
        )
    }
}

private fun parseDeclarativeLines(args: JsonObject): List<DeclarativeLineSpec> {
    val el = args["lines"] ?: return emptyList()
    if (el is JsonNull) return emptyList()
    val arr = el as? JsonArray ?: throw IllegalArgumentException("Argument 'lines' must be an array")
    require(arr.size <= MAX_DECLARATIVE_ITEMS) { "Argument 'lines' exceeds limit ($MAX_DECLARATIVE_ITEMS)" }
    return arr.mapIndexed { idx, item ->
        val obj = item as? JsonObject ?: throw IllegalArgumentException("Argument 'lines[$idx]' must be an object")
        DeclarativeLineSpec(
            id = obj.optString("id"),
            fromGx = obj.reqInt("from_gx"),
            fromGz = obj.reqInt("from_gz"),
            toGx = obj.reqInt("to_gx"),
            toGz = obj.reqInt("to_gz"),
            lineWidth = obj.optInt("line_width", 1) ?: 1,
            kind = obj.optString("kind"),
            operation = obj.optString("operation"),
            buildLevel = obj.optInt("build_level"),
            waterPresent = obj.optNullableBool("water_present"),
            terrainTag = obj.optString("terrain_tag"),
            materialId = obj.optString("material_id"),
            colorId = obj.optString("color_id"),
            stampId = obj.optString("stamp_id"),
            dependsOn = obj.optStringList("depends_on").orEmpty(),
            extraAttributes = parseExtraAttributes(obj),
        )
    }
}

private fun parseDeclarativeCells(args: JsonObject): List<DeclarativeCellSpec> {
    val el = args["cells"] ?: return emptyList()
    if (el is JsonNull) return emptyList()
    val arr = el as? JsonArray ?: throw IllegalArgumentException("Argument 'cells' must be an array")
    require(arr.size <= MAX_DECLARATIVE_ITEMS) { "Argument 'cells' exceeds limit ($MAX_DECLARATIVE_ITEMS)" }
    return arr.mapIndexed { idx, item ->
        val obj = item as? JsonObject ?: throw IllegalArgumentException("Argument 'cells[$idx]' must be an object")
        DeclarativeCellSpec(
            id = obj.optString("id"),
            gx = obj.reqInt("gx"),
            gz = obj.reqInt("gz"),
            kind = obj.optString("kind"),
            operation = obj.optString("operation"),
            buildLevel = obj.optInt("build_level"),
            waterPresent = obj.optNullableBool("water_present"),
            terrainTag = obj.optString("terrain_tag"),
            catalogId = obj.optString("catalog_id"),
            rotationDeg = obj.optInt("rotation_deg"),
            materialId = obj.optString("material_id"),
            colorId = obj.optString("color_id"),
            stampId = obj.optString("stamp_id"),
            brushSize = obj.optInt("brush_size"),
            dependsOn = obj.optStringList("depends_on").orEmpty(),
            extraAttributes = parseExtraAttributes(obj),
        )
    }
}

private fun JsonObject.optNullableBool(key: String): Boolean? {
    val el = this[key] ?: return null
    if (el is JsonNull) return null
    val prim = el as? JsonPrimitive ?: throw IllegalArgumentException("Argument '$key' must be a boolean")
    val parsed = prim.takeIf { !it.isString }?.content?.toBooleanStrictOrNull()
        ?: throw IllegalArgumentException("Argument '$key' must be a boolean")
    return parsed
}

private fun gridRectSchema(): JsonObject = schemaObject(
    properties = mapOf(
        "gx" to propInt("Minimum world-cell X coordinate."),
        "gz" to propInt("Minimum world-cell Z coordinate."),
        "width" to propInt("Positive rectangle width in cells.", min = 1, max = 512),
        "height" to propInt("Positive rectangle height in cells.", min = 1, max = 512),
    ),
    required = listOf("gx", "gz", "width", "height"),
)

private fun declarativeRectSchema(): JsonObject = schemaObject(
    properties = mapOf(
        "id" to propString("Optional unique target ID."),
        "gx" to propInt("Anchor world-cell X."),
        "gz" to propInt("Anchor world-cell Z."),
        "width" to propInt("Width in cells (>= 1).", min = 1, max = 256),
        "height" to propInt("Height in cells (>= 1).", min = 1, max = 256),
        "kind" to propString("Target kind.", enumValues = listOf("terrain", "object")),
        "operation" to propString("Declarative operation.", enumValues = BlueprintPackStore.ALLOWED_OPERATIONS.sorted()),
        "build_level" to propInt("Target build elevation level."),
        "water_present" to propBool("Explicit water state (omit for KEEP)."),
        "terrain_tag" to propString("Target terrain material/tag."),
        "material_id" to propString("Typed road/paving material ID or name (e.g. tile-11-park-stone)."),
        "color_id" to propString("Optional color group or color ID."),
        "stamp_id" to propString("Optional white-line stamp pattern ID (forces 1x1 brush)."),
        "brush_size" to propInt("Optional preferred brush size (1 or 3).", min = 1, max = 3),
        "catalog_id" to propString("Object catalog ID (for object targets)."),
        "rotation_deg" to propInt("Object rotation in degrees."),
        "depends_on" to propArray("Upstream target IDs.", propString("Target ID.")),
        "extra_attributes" to propObject("Optional extra string attributes."),
    ),
    required = listOf("gx", "gz", "width", "height"),
)

private fun declarativeLineSchema(): JsonObject = schemaObject(
    properties = mapOf(
        "id" to propString("Optional unique target ID."),
        "from_gx" to propInt("Start world-cell X."),
        "from_gz" to propInt("Start world-cell Z."),
        "to_gx" to propInt("End world-cell X."),
        "to_gz" to propInt("End world-cell Z."),
        "line_width" to propInt("Line width in cells (1..16, default 1).", min = 1, max = 16),
        "kind" to propString("Target kind.", enumValues = listOf("terrain")),
        "operation" to propString("Declarative operation.", enumValues = BlueprintPackStore.ALLOWED_OPERATIONS.sorted()),
        "build_level" to propInt("Target build elevation level."),
        "water_present" to propBool("Explicit water state (omit for KEEP)."),
        "terrain_tag" to propString("Target terrain material/tag."),
        "depends_on" to propArray("Upstream target IDs.", propString("Target ID.")),
        "extra_attributes" to propObject("Optional extra string attributes."),
    ),
    required = listOf("from_gx", "from_gz", "to_gx", "to_gz"),
)

private fun declarativeCellSchema(): JsonObject = schemaObject(
    properties = mapOf(
        "id" to propString("Optional unique target ID."),
        "gx" to propInt("World-cell X."),
        "gz" to propInt("World-cell Z."),
        "kind" to propString("Target kind.", enumValues = listOf("terrain", "object")),
        "operation" to propString("Declarative operation.", enumValues = BlueprintPackStore.ALLOWED_OPERATIONS.sorted()),
        "build_level" to propInt("Target build elevation level."),
        "water_present" to propBool("Explicit water state (omit for KEEP)."),
        "terrain_tag" to propString("Target terrain material/tag."),
        "material_id" to propString("Typed road/paving material ID or name (e.g. tile-11-park-stone)."),
        "color_id" to propString("Optional color group or color ID."),
        "stamp_id" to propString("Optional white-line stamp pattern ID (forces 1x1 brush)."),
        "brush_size" to propInt("Optional preferred brush size (1 or 3).", min = 1, max = 3),
        "catalog_id" to propString("Object catalog ID (for object targets)."),
        "rotation_deg" to propInt("Object rotation in degrees."),
        "depends_on" to propArray("Upstream target IDs.", propString("Target ID.")),
        "extra_attributes" to propObject("Optional extra string attributes."),
    ),
    required = listOf("gx", "gz"),
)

private fun executeListBlueprintMaterials(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val catalogDoc = BlueprintMaterialCatalog.loadFromPiRootOrDefault(platform.piRootOrNull())
    val groupFilter = args.optString("color_group")?.trim()?.lowercase(Locale.ROOT)?.takeIf { it.isNotEmpty() }
    val query = args.optString("query")?.trim()?.lowercase(Locale.ROOT)?.takeIf { it.isNotEmpty() }
    val filtered = catalogDoc.materials.filter { m ->
        val groupOk = groupFilter == null || m.colorGroup.equals(groupFilter, ignoreCase = true)
        val queryOk = query == null ||
            m.id.lowercase(Locale.ROOT).contains(query) ||
            m.nameZh.lowercase(Locale.ROOT).contains(query) ||
            m.nameEn.lowercase(Locale.ROOT).contains(query) ||
            m.csvCode.lowercase(Locale.ROOT) == query ||
            m.aliases.any { it.lowercase(Locale.ROOT).contains(query) }
        groupOk && queryOk
    }
    return CapabilityResult.Success(
        buildJsonObject {
            put("count", filtered.size)
            put("total_catalog_count", catalogDoc.materials.size)
            put(
                "color_groups",
                buildJsonArray {
                    for (g in BlueprintMaterialCatalog.colorGroups) add(JsonPrimitive(g))
                },
            )
            put(
                "materials",
                buildJsonArray {
                    for (m in filtered) {
                        add(
                            buildJsonObject {
                                put("id", m.id)
                                put("index", m.index)
                                put("csv_code", m.csvCode)
                                put("name_zh", m.nameZh)
                                put("name_en", m.nameEn)
                                put("color_group", m.colorGroup)
                                put("match_hex", m.matchHex)
                                put("match_rgb", buildJsonArray { m.matchRgb.forEach { add(JsonPrimitive(it)) } })
                                put("preview_rgb", buildJsonArray { m.previewRgb.forEach { add(JsonPrimitive(it)) } })
                                put("ublk_field8_id", m.ublkField8Id?.let(::JsonPrimitive) ?: JsonNull)
                                put("local_road_key", m.localRoadKey?.let(::JsonPrimitive) ?: JsonNull)
                            },
                        )
                    }
                },
            )
            put(
                "stamps",
                buildJsonArray {
                    for (s in catalogDoc.stamps) {
                        add(
                            buildJsonObject {
                                put("id", s.id)
                                put("type", s.type)
                                put("symbol", s.symbol)
                                put("mask", s.mask)
                            },
                        )
                    }
                },
            )
        },
    )
}

private fun executeReplaceBlueprintMaterial(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val store = BlueprintPackStore(piRoot)
    val packId = args.optString("pack_id") ?: store.getActivePackId()
        ?: return CapabilityResult.Failure("no_active_pack", "No active blueprint pack; pass pack_id or activate a pack first.")
    require(BlueprintPackStore.isSafePackId(packId)) { "Unsafe pack_id rejected: $packId" }
    val loaded = store.loadPack(packId)
        ?: return CapabilityResult.Failure("not_found", "Blueprint pack not found: $packId")

    val catalog = BlueprintMaterialCatalog.loadFromPiRootOrDefault(piRoot).materials
    val clear = args.optBool("clear", false)
    val respectProtected = args.optBool("respect_protected", true)
    val recompile3x3 = args.optBool("recompile_3x3", true)
    val selObj = args["selection_rect"] as? JsonObject
    val selectionRect = selObj?.let {
        GridRect(
            gx = it.reqInt("gx"),
            gz = it.reqInt("gz"),
            width = it.reqInt("width"),
            height = it.reqInt("height"),
        )
    }

    val unlockedRaw = args.optStringList("unlocked_materials").orEmpty()
    val fromMaterial = args.optString("from_material")
    val fromColorGroup = args.optString("from_color_group")
    val toMaterial = if (clear) null else args.optString("to_material")

    val outcome = when {
        unlockedRaw.isNotEmpty() -> {
            val resolvedUnlocked = unlockedRaw.mapNotNull { BlueprintMaterialCatalog.resolve(it, catalog)?.id }.toSet()
            require(resolvedUnlocked.isNotEmpty()) { "None of unlocked_materials matched known materials." }
            BlueprintMaterialReplacer.replaceUnsupportedMaterials(
                document = loaded.document,
                unlockedMaterialIds = resolvedUnlocked,
                metric = PaletteDistanceMetric.fromWire(args.optString("metric")),
                selectionRect = selectionRect,
                respectProtected = respectProtected,
                recompile3x3 = recompile3x3,
                catalog = catalog,
            )
        }
        !fromColorGroup.isNullOrBlank() -> {
            if (!clear) require(!toMaterial.isNullOrBlank()) { "to_material is required unless clear=true." }
            BlueprintMaterialReplacer.replaceColorGroup(
                document = loaded.document,
                fromColorGroup = fromColorGroup,
                toMaterialId = toMaterial,
                selectionRect = selectionRect,
                respectProtected = respectProtected,
                recompile3x3 = recompile3x3,
                catalog = catalog,
            )
        }
        !fromMaterial.isNullOrBlank() -> {
            if (!clear) require(!toMaterial.isNullOrBlank()) { "to_material is required unless clear=true." }
            BlueprintMaterialReplacer.replaceMaterial(
                document = loaded.document,
                fromMaterialId = fromMaterial,
                toMaterialId = toMaterial,
                selectionRect = selectionRect,
                respectProtected = respectProtected,
                recompile3x3 = recompile3x3,
                catalog = catalog,
            )
        }
        else -> throw IllegalArgumentException(
            "Provide one of: from_material, from_color_group, or unlocked_materials.",
        )
    }

    val saved = if (outcome.replacedCellCount > 0) {
        when (val res = store.saveDocument(
            document = outcome.document,
            name = loaded.meta.name,
            source = loaded.meta.source,
            packIdOverride = loaded.meta.packId,
            activate = (store.getActivePackId() == loaded.meta.packId),
            description = loaded.meta.description,
        )) {
            is BlueprintPackImportResult.Success -> res.meta
            is BlueprintPackImportResult.Failure -> return CapabilityResult.Failure(res.code, res.message)
        }
    } else {
        loaded.meta
    }

    fun summaryArray(items: List<BlueprintMaterialSummaryItem>) = buildJsonArray {
        for (it in items) {
            add(
                buildJsonObject {
                    put("material_id", it.materialId)
                    put("name_zh", it.nameZh)
                    put("color_group", it.colorGroup)
                    put("cell_count", it.cellCount)
                    put("brush_3x3", it.brush3x3Count)
                    put("brush_1x1", it.brush1x1Count)
                },
            )
        }
    }

    return CapabilityResult.Success(
        buildJsonObject {
            put("pack_id", saved.packId)
            put("revision", outcome.document.revision)
            put("replaced_cell_count", outcome.replacedCellCount)
            put("skipped_protected_count", outcome.skippedProtectedCount)
            put("packed_3x3_before", outcome.packed3x3Before)
            put("packed_3x3_after", outcome.packed3x3After)
            put("packed_1x1_before", outcome.packed1x1Before)
            put("packed_1x1_after", outcome.packed1x1After)
            put(
                "mapping_applied",
                buildJsonObject {
                    for ((k, v) in outcome.mappingApplied) {
                        put(k, v?.let(::JsonPrimitive) ?: JsonNull)
                    }
                },
            )
            put("after_materials", summaryArray(outcome.afterSummary))
        },
    )
}

private fun executeImportRoadPlan(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val rawText = args.reqString("raw_text")
    val name = args.reqString("name")
    val packId = args.optString("pack_id")
    val islandType = args.optString("island_type") ?: "default_island"
    val anchorGx = args.optInt("anchor_gx", 400) ?: 400
    val anchorGz = args.optInt("anchor_gz", 200) ?: 200
    val buildLevel = (args.optInt("build_level", 1) ?: 1).coerceIn(0, 10)
    val pack3x3 = args.optBool("pack_3x3", true)
    val activate = args.optBool("activate", true)

    val store = BlueprintPackStore(piRoot)
    val resolvedId = packId?.takeIf { it.isNotBlank() } ?: BlueprintPackStore.deriveSafePackId(name)
    val matched = BlueprintPaletteMatcher.importRoadPlanOrCsv(
        rawText = rawText,
        anchorGx = anchorGx,
        anchorGz = anchorGz,
        buildLevel = buildLevel,
        blueprintId = resolvedId,
        islandType = islandType,
        pack3x3 = pack3x3,
    ).getOrElse { err ->
        return CapabilityResult.Failure("road_plan_import_error", err.message ?: "Failed to parse road plan.")
    }

    return when (val saved = store.saveDocument(
        document = matched.document,
        name = name,
        source = BlueprintPackSource.AI_MCP,
        packIdOverride = packId,
        activate = activate,
    )) {
        is BlueprintPackImportResult.Failure -> CapabilityResult.Failure(saved.code, saved.message)
        is BlueprintPackImportResult.Success -> CapabilityResult.Success(
            buildJsonObject {
                put("meta", packMetaJson(saved.meta, isActive = activate))
                put("width", matched.width)
                put("height", matched.height)
                put("packed_3x3_count", matched.packed3x3Count)
                put("packed_1x1_count", matched.packed1x1Count)
                put("stamp_count", matched.stampCount)
                put(
                    "material_counts",
                    buildJsonObject {
                        for ((k, v) in matched.materialCounts) put(k, v)
                    },
                )
            },
        )
    }
}

private fun executeSetBlueprintPosition(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val store = BlueprintPackStore(piRoot)
    val packId = args.optString("pack_id") ?: store.getActivePackId()
        ?: return CapabilityResult.Failure("no_active_pack", "No active blueprint pack is set.")
    require(BlueprintPackStore.isSafePackId(packId)) { "Unsafe pack_id rejected: $packId" }

    val loaded = store.loadPack(packId)
        ?: return CapabilityResult.Failure("not_found", "Blueprint pack not found: $packId")
    val anchorGx = args.optInt("anchor_gx")
        ?: return CapabilityResult.Failure("invalid_arguments", "Missing required integer anchor_gx.")
    val anchorGz = args.optInt("anchor_gz")
        ?: return CapabilityResult.Failure("invalid_arguments", "Missing required integer anchor_gz.")
    val anchorMode = args.optString("anchor_mode")?.lowercase() ?: "top_left"
    require(anchorMode == "top_left" || anchorMode == "center") {
        "anchor_mode must be 'top_left' or 'center', got '$anchorMode'."
    }

    val moved = BlueprintMaterialReplacer.reanchorDocument(
        document = loaded.document,
        targetGx = anchorGx,
        targetGz = anchorGz,
        anchorByCenter = (anchorMode == "center"),
    )
    val wasActive = store.getActivePackId() == packId
    val saved = when (val res = store.saveDocument(
        document = moved,
        name = loaded.meta.name,
        source = loaded.meta.source,
        packIdOverride = loaded.meta.packId,
        activate = wasActive,
        description = loaded.meta.description,
    )) {
        is BlueprintPackImportResult.Failure -> return CapabilityResult.Failure(res.code, res.message)
        is BlueprintPackImportResult.Success -> res.meta
    }

    val cells = moved.targets.flatMap { it.footprintCells() }
    val minGx = cells.minOfOrNull { it.gx } ?: anchorGx
    val maxGx = cells.maxOfOrNull { it.gx } ?: anchorGx
    val minGz = cells.minOfOrNull { it.gz } ?: anchorGz
    val maxGz = cells.maxOfOrNull { it.gz } ?: anchorGz
    return CapabilityResult.Success(
        buildJsonObject {
            put("pack_id", saved.packId)
            put("revision", moved.revision)
            put("anchor_mode", anchorMode)
            put("min_gx", minGx)
            put("max_gx", maxGx)
            put("min_gz", minGz)
            put("max_gz", maxGz)
            put("center_gx", Math.floorDiv(minGx + maxGx, 2))
            put("center_gz", Math.floorDiv(minGz + maxGz, 2))
            put("cell_count", cells.size)
        },
    )
}

private fun executeAutoPlanBlueprintSite(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val store = BlueprintPackStore(piRoot)
    val packId = args.optString("pack_id") ?: store.getActivePackId()
        ?: return CapabilityResult.Failure("no_active_pack", "No active blueprint pack is set.")
    require(BlueprintPackStore.isSafePackId(packId)) { "Unsafe pack_id rejected: $packId" }

    val loaded = store.loadPack(packId)
        ?: return CapabilityResult.Failure("not_found", "Blueprint pack not found: $packId")
    val cells = loaded.document.targets.flatMap { it.footprintCells() }
    if (cells.isEmpty()) {
        return CapabilityResult.Failure("empty_blueprint", "Blueprint pack '$packId' has no target cells.")
    }
    val width = cells.maxOf { it.gx } - cells.minOf { it.gx } + 1
    val height = cells.maxOf { it.gz } - cells.minOf { it.gz } + 1

    val islandId = args.optString("island_id")
    val quadrant = args.optString("quadrant") ?: "top_right"
    val marginCells = (args.optInt("margin_cells", 2) ?: 2).coerceIn(0, 8)
    val topK = (args.optInt("top_k", 3) ?: 3).coerceIn(1, 10)
    val applyBest = args.optBool("apply", false)

    val plan = BlueprintSitePlanner.planBestSites(
        piRoot = piRoot,
        width = width,
        height = height,
        islandId = islandId,
        quadrant = quadrant,
        marginCells = marginCells,
        topK = topK,
    ).getOrElse { err ->
        return CapabilityResult.Failure("site_plan_failed", err.message ?: "Failed to auto-plan blueprint site.")
    }

    var appliedRevision: Int? = null
    if (applyBest && plan.candidates.isNotEmpty()) {
        val best = plan.candidates.first()
        val moved = BlueprintMaterialReplacer.reanchorDocument(
            document = loaded.document,
            targetGx = best.topLeftGx,
            targetGz = best.topLeftGz,
            anchorByCenter = false,
        )
        val wasActive = store.getActivePackId() == packId
        when (val saved = store.saveDocument(
            document = moved,
            name = loaded.meta.name,
            source = loaded.meta.source,
            packIdOverride = loaded.meta.packId,
            activate = wasActive,
            description = loaded.meta.description,
        )) {
            is BlueprintPackImportResult.Failure -> return CapabilityResult.Failure(saved.code, saved.message)
            is BlueprintPackImportResult.Success -> appliedRevision = moved.revision
        }
    }

    return CapabilityResult.Success(
        buildJsonObject {
            put("pack_id", packId)
            put("island_id", plan.islandId)
            put("quadrant", plan.quadrant)
            put("blueprint_width", width)
            put("blueprint_height", height)
            put("applied", appliedRevision != null)
            if (appliedRevision != null) put("revision", appliedRevision)
            put(
                "candidates",
                buildJsonArray {
                    for (c in plan.candidates) {
                        add(
                            buildJsonObject {
                                put("rank", c.rank)
                                put("top_left_gx", c.topLeftGx)
                                put("top_left_gz", c.topLeftGz)
                                put("center_gx", c.centerGx)
                                put("center_gz", c.centerGz)
                                put("min_gx", c.minGx)
                                put("max_gx", c.maxGx)
                                put("min_gz", c.minGz)
                                put("max_gz", c.maxGz)
                                put("target_elevation_layer", c.targetElevationLayer)
                                put("walkable_cells", c.walkableCells)
                                put("obstacle_cells", c.obstacleCells)
                                put("flat_cells", c.flatCells)
                                put("leveling_needed_cells", c.levelingNeededCells)
                                put("margin_clear_ratio", c.marginClearRatio)
                                put("foundation_ready", c.foundationReady)
                                put("score", c.score)
                            },
                        )
                    }
                },
            )
        },
    )
}

private fun executeExtractBlueprintRegion(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val piRoot = platform.piRootOrNull()
        ?: return CapabilityResult.Failure("not_ready", "PI root is not installed or ready.")
    val sourceMinGx = args.reqInt("source_min_gx")
    val sourceMaxGx = args.reqInt("source_max_gx")
    val sourceMinGz = args.reqInt("source_min_gz")
    val sourceMaxGz = args.reqInt("source_max_gz")
    val name = args.reqString("name")
    val packId = args.optString("pack_id")
    if (packId != null) {
        require(BlueprintPackStore.isSafePackId(packId)) { "Unsafe pack_id rejected: $packId" }
    }
    val islandType = args.optString("island_type") ?: "default_island"
    val islandId = args.optString("island_id")
    val ublkPath = args.optString("ublk_path")
    val explicitUblk = ublkPath?.takeIf { it.isNotBlank() }?.let { java.io.File(it) }
    val targetGx = args.optInt("target_gx")
    val targetGz = args.optInt("target_gz")
    require((targetGx == null) == (targetGz == null)) {
        "Both target_gx and target_gz must be provided together."
    }
    val autoQuad = args.optString("auto_plan_quadrant")
    val marginCells = (args.optInt("margin_cells", 2) ?: 2).coerceIn(0, 8)
    val baselineElev = args.optInt("baseline_elevation")
    val includeElev = args.optBool("include_elevation", true)
    val includeWater = args.optBool("include_water", true)
    val includeRoads = args.optBool("include_roads", true)
    val includeStamps = args.optBool("include_stamps", true)
    val omitBaselineFlat = args.optBool("omit_baseline_flat", true)
    val pack3x3 = args.optBool("pack_3x3", true)
    val activate = args.optBool("activate", true)

    val extracted = BlueprintRegionExtractor.extractRegion(
        piRoot = piRoot,
        request = BlueprintRegionExtractRequest(
            sourceMinGx = sourceMinGx,
            sourceMaxGx = sourceMaxGx,
            sourceMinGz = sourceMinGz,
            sourceMaxGz = sourceMaxGz,
            name = name,
            packId = packId,
            islandType = islandType,
            islandId = islandId,
            ublkFile = explicitUblk,
            targetTopLeftGx = targetGx,
            targetTopLeftGz = targetGz,
            autoPlanQuadrant = autoQuad,
            marginCells = marginCells,
            baselineElevation = baselineElev,
            includeElevation = includeElev,
            includeWater = includeWater,
            includeRoads = includeRoads,
            includeStamps = includeStamps,
            omitBaselineFlat = omitBaselineFlat,
            pack3x3 = pack3x3,
        ),
    ).getOrElse { err ->
        return CapabilityResult.Failure("extract_region_failed", err.message ?: "Failed to extract blueprint region.")
    }

    val store = BlueprintPackStore(piRoot)
    return when (val saved = store.saveDocument(
        document = extracted.document,
        name = name,
        source = BlueprintPackSource.AI_MCP,
        packIdOverride = packId ?: extracted.document.blueprintId,
        activate = activate,
        description = "1:1 extracted (${extracted.sourceKind}, ${extracted.sourceWidth}x${extracted.sourceHeight})",
    )) {
        is BlueprintPackImportResult.Failure -> CapabilityResult.Failure(saved.code, saved.message)
        is BlueprintPackImportResult.Success -> CapabilityResult.Success(
            buildJsonObject {
                put("pack", packMetaJson(saved.meta, isActive = activate || store.getActivePackId() == saved.meta.packId))
                put("source_kind", extracted.sourceKind)
                put("source_width", extracted.sourceWidth)
                put("source_height", extracted.sourceHeight)
                put("shift_dx", extracted.shiftDx)
                put("shift_dz", extracted.shiftDz)
                put("baseline_elevation", extracted.baselineElevation)
                put("elevation_cell_count", extracted.elevationCellCount)
                put("water_cell_count", extracted.waterCellCount)
                put("road_cell_count", extracted.roadCellCount)
                put("stamp_cell_count", extracted.stampCellCount)
                put("target_count", extracted.document.targets.size)
                put("unknown_road_field8_ids", buildJsonArray { extracted.unknownRoadField8Ids.forEach { add(JsonPrimitive(it)) } })
                extracted.autoPlannedSite?.let { site ->
                    put(
                        "auto_planned_site",
                        buildJsonObject {
                            put("island_id", site.islandId)
                            put("top_left_gx", site.topLeftGx)
                            put("top_left_gz", site.topLeftGz)
                            put("center_gx", site.centerGx)
                            put("center_gz", site.centerGz)
                            put("target_elevation_layer", site.targetElevationLayer)
                            put("foundation_ready", site.foundationReady)
                            put("score", site.score)
                        },
                    )
                }
            },
        )
    }
}
