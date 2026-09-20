#include "stdafx.h"
#include "mcpserver.h"
#include "utils/array_utils.h"
#include "mcp_json.h"
#include "mcp_reference_tools.h"
#include "mcp_sexp_forest.h"
#include "mcp_ships.h"      // mcp_ship_flag_excluded
#include "mcp_utils.h"
#include "mcp_wings.h"      // mcp_wing_flag_excluded

#include <jansson.h>
#include <climits>
#include <cstring>
#include <mutex>
#include <thread>

#include "globalincs/utility.h"

#include "mainfrm.h"
#include "ship/ship.h"
#include "weapon/weapon.h"
#include "species_defs/species_defs.h"
#include "parse/parselo.h"
#include "parse/sexp.h"
#include "parse/sexp/sexp_lookup.h"
#include "menuui/techmenu.h"
#include "iff_defs/iff_defs.h"
#include "hud/hudsquadmsg.h"
#include "mission/missionmessage.h"
#include "mod_table/mod_table.h"
#include "cfile/cfile.h"
#include "cfile/cfilesystem.h"
#include "cmdline/cmdline.h"
#include "def_files/def_files.h"
#include "graphics/software/FontManager.h"
#include "graphics/software/FSFont.h"
#include "scripting/doc_json.h"
#include "scripting/scripting.h"
#include "ai/ai.h"
#include "ai/ai_profiles.h"
#include "sound/ds.h"
#include "mission/missionparse.h"
#include "mission/missionbriefcommon.h"
#include "gamesnd/eventmusic.h"


// ---------------------------------------------------------------------------
// Thread safety note
// ---------------------------------------------------------------------------
// Reference tool handlers run on Mongoose worker threads and read global game
// data arrays (Ship_info, Weapon_info, Species_info, Iff_info, Operators,
// Intel_info, Ship_types, Personas, etc.) without synchronization.
//
// CONTRACT: These arrays are populated during game data parsing at startup
// (before mcp_server_start() is called) and MUST NOT be modified while the
// MCP server is running.  If this invariant ever changes (e.g. hot-reload
// of table data while the server is active), a reader lock must be added to
// all reference tool handlers.
//
// Data that does NOT satisfy the startup-static invariant must never be read
// from a worker thread:
//  - polymodel data can be freed by the main thread at any time (mission load
//    calls model_free_all), so model reads are marshaled via REFERENCE_TOOL;
//  - cfile has global state the main thread uses freely (mission save/load,
//    model/texture loads), so cfile reads either happen eagerly in
//    mcp_reference_tools_init() (main thread, before the server starts) or
//    are marshaled via REFERENCE_TOOL (list_missions, get_root_paths);
//  - the Messages vector reallocates when mission messages are added, so
//    the builtin talking heads are snapshotted at init.
//
// Shared JSON caches (model_details_cache, dockpoints_cache,
// scripting_api_cache, reference_notes_cache) are immutable once populated
// and may be READ concurrently, but jansson refcounts are NOT atomic: never
// json_incref/json_copy a shared subtree into a response from a worker
// thread -- use json_deep_copy, which only reads the source.  Cache writes
// happen at init or on the main thread, with the map structure guarded by
// its mutex where workers also probe it.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Model details cache
// ---------------------------------------------------------------------------

static std::mutex model_cache_mutex;
static SCP_unordered_map<SCP_string, json_t*> model_details_cache;
static SCP_unordered_map<SCP_string, json_t*> dockpoints_cache;

// ---------------------------------------------------------------------------
// Scripting API cache
// ---------------------------------------------------------------------------

static std::thread s_cache_warmup_thread;

static std::mutex scripting_api_cache_mutex;
static json_t* scripting_api_cache = nullptr;

static const SCP_vector<const char *> scripting_misc_sections = { "conditions", "options", "globalVars" };

// Returns the effective weapon category.  Most beam weapons have subtype
// WP_LASER (because they appear in #Primary Weapons), so we use is_beam()
// rather than relying on the raw subtype field.
static const char *weapon_category_str(const weapon_info &wip)
{
	if (wip.is_beam())
		return "beam";
	if (wip.is_secondary())
		return "secondary";
	return "primary";
}

static const char *subsystem_type_str(int type)
{
	switch (type) {
		case SUBSYSTEM_ENGINE:        return "engine";
		case SUBSYSTEM_TURRET:        return "turret";
		case SUBSYSTEM_RADAR:         return "radar";
		case SUBSYSTEM_NAVIGATION:    return "navigation";
		case SUBSYSTEM_COMMUNICATION: return "communication";
		case SUBSYSTEM_WEAPONS:       return "weapons";
		case SUBSYSTEM_SENSORS:       return "sensors";
		case SUBSYSTEM_SOLAR:         return "solar panel";
		case SUBSYSTEM_GAS_COLLECT:   return "gas collector";
		case SUBSYSTEM_ACTIVATION:    return "activation";
		case SUBSYSTEM_UNKNOWN:       return "unknown";
		default: return "unknown";
	}
}

static const SCP_vector<const char*> subtype_enum_values = { "primary", "secondary", "beam" };

// ---------------------------------------------------------------------------
// Tool schema registration
// ---------------------------------------------------------------------------

static json_t *get_reference_notes();

static void register_list_ship_types(json_t *tools)
{
	register_tool(tools, "list_ship_types",
		"List all ship types (e.g. fighter, bomber, cruiser, capital). "
		"Ship types are abstract categories; individual ship classes belong to a type.",
		json_object());
}

static void register_get_ship_type(json_t *tools)
{
	register_tool_with_required_string(tools, "get_ship_type",
		"Get detailed information about a ship type, including AI behavior flags.",
		"name", "Name of the ship type (e.g. \"fighter\")");
}

static void register_list_ship_classes(json_t *tools)
{
	json_t *props = json_object();
	add_string_prop(props, "species", "Filter by species name (e.g. \"Terran\")");
	add_string_prop(props, "ship_type", "Filter by ship type name (e.g. \"fighter\")");
	register_tool(tools, "list_ship_classes",
		"List all ship classes with summary info. Optionally filter by species and/or ship type.",
		props);
}

static void register_get_ship_class(json_t *tools)
{
	register_tool_with_required_string(tools, "get_ship_class",
		"Get detailed stats for a specific ship class, including hull, shields, "
		"speed, weapons, and per-bank weapon restrictions. See also get_ship_class_model_details "
		"for ship class information that depends on the 3D model.",
		"name", "Name of the ship class (e.g. \"GTF Ulysses\")");
}

static void register_list_weapon_classes(json_t *tools)
{
	json_t *props = json_object();
	add_string_enum_prop(props, "subtype",
		"Filter by subtype: \"primary\", \"secondary\", or \"beam\"",
		subtype_enum_values);
	register_tool(tools, "list_weapon_classes",
		"List all weapon classes with summary info. Optionally filter by subtype.",
		props);
}

static void register_get_weapon_class(json_t *tools)
{
	register_tool_with_required_string(tools, "get_weapon_class",
		"Get detailed stats for a specific weapon, including damage and damage-per-second (dps) against hulls, shields, and subsystems.",
		"name", "Name of the weapon (e.g. \"Subach HL-7\")");
}

static void register_list_species(json_t *tools)
{
	register_tool(tools, "list_species",
		"List all species defined in the game (e.g. Terran, Vasudan, Shivan).",
		json_object());
}

static void register_list_iffs(json_t *tools)
{
	register_tool(tools, "list_iffs",
		"List all IFF (Identify Friend or Foe) definitions. IFFs define faction allegiances and determine who attacks whom.",
		json_object());
}

static void register_get_iff(json_t *tools)
{
	register_tool_with_required_string(tools, "get_iff",
		"Get details for a specific IFF, including color, attack relationships, and flags.",
		"name", "Name of the IFF (e.g. \"Friendly\")");
}

static void register_list_intel_entries(json_t *tools)
{
	register_tool(tools, "list_intel_entries",
		"List all intel/tech database entries. These contain universe lore and descriptions.",
		json_object());
}

static void register_get_intel_entry(json_t *tools)
{
	register_tool_with_required_string(tools, "get_intel_entry",
		"Get the full text of an intel/tech database entry, including its description and custom data.",
		"name", "Name of the intel entry");
}

static void register_list_sexp_categories(json_t *tools)
{
	register_tool(tools, "list_sexp_categories",
		"List all SEXP operator categories and their subcategories, with operator "
		"counts per category. Use this to discover the category hierarchy before "
		"listing operators.",
		json_object());
}

static void register_list_sexp_operators(json_t *tools)
{
	json_t *props = json_object();
	add_string_prop(props, "category", "Filter by category name (e.g. \"Objectives\", \"Change\", \"Status\", \"Conditional\"). Use list_sexp_categories to see valid names.");
	add_string_prop(props, "subcategory", "Filter by subcategory name (requires category to also be specified)");
	add_string_prop(props, "search", "Fuzzy search against operator names. Results are sorted by match quality.");
	register_tool(tools, "list_sexp_operators",
		"List SEXP (S-expression) operators used in mission event logic. "
		"Optionally filter by category, subcategory, and/or fuzzy name search. "
		"max_args is -1 for variadic (unlimited argument) operators.",
		props);
}

static void register_get_sexp_operator(json_t *tools)
{
	register_tool_with_required_string(tools, "get_sexp_operator",
		"Get full details of a SEXP operator, including help text, argument types, "
		"return type, category, and whether it is a dynamic (mod-provided) SEXP. "
		"max_args is -1 for variadic operators; for these, argument_types contains "
		"only the fixed argument group and variadic_argument_types contains the "
		"repeating argument group.",
		"name", "Name of the SEXP operator (e.g. \"is-destroyed-delay\")");
}

static void register_get_mod_info(json_t *tools)
{
	register_tool(tools, "get_mod_info",
		"Get information about the current mod, including its setting, factions, "
		"lore, and mission design conventions. Returns Markdown. Call this early "
		"in a session to understand the context you are working in.",
		json_object());
}

static void register_list_reference_notes(json_t *tools)
{
	json_t *props = json_object();

	// Build category enum dynamically from the reference notes file
	SCP_vector<const char *> category_values;
	json_t *notes_for_categories = get_reference_notes();
	if (notes_for_categories && json_is_array(notes_for_categories)) {
		size_t idx;
		json_t *entry;
		json_array_foreach(notes_for_categories, idx, entry) {
			const char *cat = json_string_value(json_object_get(entry, "category"));
			if (cat) {
				bool already_listed = false;
				for (const char *existing : category_values) {
					if (stricmp(existing, cat) == 0) {
						already_listed = true;
						break;
					}
				}
				if (!already_listed)
					category_values.push_back(cat);
			}
		}
	}

	if (!category_values.empty())
		add_string_enum_prop(props, "category",
			"Filter by category. Omit to list all.",
			category_values);

	add_string_prop(props, "search",
		"Fuzzy search against topic names. Results are sorted by match quality.");
	register_tool(tools, "list_reference_notes",
		"List reference notes about FreeSpace game concepts and domain knowledge. "
		"Returns topic names with categories and descriptions. "
		"Use get_reference_note to read the full text of a specific topic.",
		props);
}

static void register_get_reference_note(json_t *tools)
{
	register_tool_with_required_string(tools, "get_reference_note",
		"Get the full text of a specific reference note. "
		"Use list_reference_notes to discover available topics.",
		"topic", "Topic name to look up.");
}

static void register_get_sexp_argument_type(json_t *tools)
{
	json_t *props = json_object();
	add_string_prop(props, "name",
		"Argument type name as returned by get_sexp_operator (e.g. \"ship\", \"ship_or_wing\"). "
		"Omit to list all known argument types.");
	register_tool(tools, "get_sexp_argument_type",
		"Get details about a SEXP argument type, including what values it accepts. "
		"Call without arguments to list all known argument types.",
		props);
}

static void register_get_sexp_return_type(json_t *tools)
{
	json_t *props = json_object();
	add_string_prop(props, "name",
		"Return type name as returned by get_sexp_operator (e.g. \"boolean\", \"number\"). "
		"Omit to list all known return types.");
	register_tool(tools, "get_sexp_return_type",
		"Get details about a SEXP return type, including what argument types it is compatible with. "
		"Call without arguments to list all known return types.",
		props);
}

static void register_list_sexp_argument_values(json_t *tools)
{
	json_t *props = json_object();
	add_string_prop(props, "name",
		"Argument type name as returned by get_sexp_operator or get_sexp_argument_type "
		"(e.g. \"iff\", \"ship_flag\", \"skill_level\")");
	add_integer_prop(props, "node",
		"Sexp_nodes[] index for context-filtered results "
		"(e.g. to get only subsystems of a specific ship). Omit for unfiltered results.");
	add_integer_prop(props, "arg_index",
		"Argument position within the operator at 'node' (1-based). "
		"Used together with 'node' for context filtering.");
	json_t *req = json_array();
	json_array_append_new(req, json_string("name"));
	register_tool(tools, "list_sexp_argument_values",
		"List the valid values for a SEXP argument type. "
		"Without the optional 'node' parameter, returns all possible values. "
		"With 'node', returns context-filtered values (e.g. only subsystems belonging "
		"to the ship specified in an earlier argument of the same SEXP operator). "
		"Some types depend on the current mission (e.g. 'ship' returns ships in the "
		"loaded mission).",
		props, req);
}

static void register_get_ship_class_model_details(json_t *tools)
{
	register_tool_with_required_string(tools, "get_ship_class_model_details",
		"Get 3D model details for a ship class, including subsystems, bounding box "
		"dimensions, docking bays, and navigation paths (for subsystem attack, docking, and "
		"fighter bay arrival/departure). All coordinate information is in the model's "
		"local reference frame. Note: if there is no ship with this ship class in the "
		"current mission, this tool may take several seconds to respond while the model is "
		"temporarily loaded into memory.",
		"ship_class", "Name of the ship class (e.g. \"GTD Orion\")");
}

static void register_list_ship_class_dockpoints(json_t *tools)
{
	register_tool_with_required_string(tools, "list_ship_class_dockpoints",
		"List the dockpoints on a ship class as { name, dock_types, position, normal }, "
		"all in the model's local reference frame. dock_types is a subset of "
		"[\"cargo\", \"rearm\", \"generic\"]. Use get_ship_class_model_details if you "
		"also need spline path names or other model data. As with that tool, this one may "
		"take several seconds to respond if there is no ship with this ship class in the "
		"current mission.",
		"ship_class", "Name of the ship class.");
}

static void register_subsystem_names_compare(json_t *tools)
{
	json_t *props = json_object();
	add_string_prop(props, "name1", "First subsystem name");
	add_string_prop(props, "name2", "Second subsystem name");
	json_t *req = json_array();
	json_array_append_new(req, json_string("name1"));
	json_array_append_new(req, json_string("name2"));
	register_tool(tools, "subsystem_names_compare",
		"Compare the ordering of two subsystem names using the engine's special comparison that handles minor allowable variations (e.g. trailing 's'). "
		"Returns an integer: negative if name1 < name2, 0 if equal, positive if name1 > name2 (like strcmp). "
		"Use this for sorting; use subsystem_names_equal for simple equality checks. Always use one of these tools "
		"instead of common string comparison for subsystem names.",
		props, req);
}

static void register_subsystem_names_equal(json_t *tools)
{
	json_t *props = json_object();
	add_string_prop(props, "name1", "First subsystem name");
	add_string_prop(props, "name2", "Second subsystem name");
	json_t *req = json_array();
	json_array_append_new(req, json_string("name1"));
	json_array_append_new(req, json_string("name2"));
	register_tool(tools, "subsystem_names_equal",
		"Check whether two subsystem names are considered equal using the engine's special comparison that handles minor allowable variations (e.g. trailing 's'). "
		"Returns a boolean. "
		"Use this for simple equality checks; use subsystem_names_compare for sorting. Always use one of these tools "
		"instead of common string comparison for subsystem names.",
		props, req);
}

static void register_coordinate_transform(json_t *tools)
{
	json_t *props = json_object();
	static const SCP_vector<const char*> mode_values = { "local_to_world", "world_to_local" };
	add_string_enum_prop(props, "mode",
		"Transform direction: \"local_to_world\" or \"world_to_local\"",
		mode_values);
	add_matrix_prop(props, "reference_frame_orientation",
		"Reference frame orientation matrix (e.g. a ship's orientation)");
	add_vec3d_prop(props, "reference_frame_position",
		"Reference frame world position. Defaults to origin. Only affects position transforms.");
	add_vec3d_prop(props, "position",
		"A position to transform (applies rotation + translation)");
	add_vec3d_prop(props, "normal",
		"A direction/normal vector to transform (rotation only, no translation)");
	add_matrix_prop(props, "orientation",
		"An orientation matrix to compose with the reference frame orientation");
	json_t *req = json_array();
	json_array_append_new(req, json_string("mode"));
	json_array_append_new(req, json_string("reference_frame_orientation"));
	register_tool(tools, "coordinate_transform",
		"Transform a position, direction/normal vector, and/or orientation matrix between "
		"a local reference frame and world coordinates. Provide the reference frame via "
		"'reference_frame_orientation' (and optionally 'reference_frame_position'), then "
		"supply at least one of 'position', 'normal', or 'orientation' to transform "
		"(at least one is required; rejected otherwise). "
		"All coordinate data uses the engine's left-handed coordinate system "
		"(+X right, +Y up, +Z forward).",
		props, req);
}

static void register_list_persona_types(json_t *tools)
{
	register_tool(tools, "list_persona_types",
		"List all persona type strings (e.g. \"wingman\", \"support\", \"large\", \"command\").",
		json_object());
}

static void register_list_personas(json_t *tools)
{
	register_tool(tools, "list_personas",
		"List all available personas. Personas define who delivers a message "
		"(e.g. a wingman, support ship, or command). Returns each persona's name, "
		"type, and compatible species. Use persona names with create_message and "
		"update_message.",
		json_object());
}

static void register_list_talking_heads(json_t *tools)
{
	register_tool(tools, "list_talking_heads",
		"List all available talking head animations. Includes heads referenced by "
		"existing messages, hardcoded heads (unless disabled by mod), and custom "
		"heads defined in the mod table. Message talking heads are almost always "
		"assigned from this list, but on rare occasions can be unique.",
		json_object());
}

static void register_list_missions(json_t *tools)
{
	register_tool(tools, "list_missions",
		"List all mission files (.fs2) the game can see, grouped by the root they come from. "
		"Each entry has a 'label' (as in get_root_paths), the 'path' of that root's missions "
		"directory or of the packfile, a 'packed' flag, and the 'missions' found there, with "
		"filename and last-modified timestamp. Entries are in search order, so if the same "
		"filename appears in more than one entry, the earliest entry is the one that loads. "
		"Pass a bare filename to load_mission rather than building a path; missions in a "
		"packed entry can be loaded but not saved to.",
		json_object());
}

static void register_list_fonts(json_t *tools)
{
	register_tool(tools, "list_fonts",
		"List all fonts loaded from fonts.tbl and modular font tables (*-fnt.tbm). "
		"Returns each font's name, filename, and type (volition_font or truetype). "
		"Font names are used in fiction viewer stages and other UI references.",
		json_object());
}

static void register_list_ai_classes(json_t *tools)
{
	register_tool(tools, "list_ai_classes",
		"List all AI classes defined in ai.tbl. "
		"AI classes control per-ship AI behavior (accuracy, evasion, courage, etc.).",
		json_object());
}

static void register_list_subsystem_types(json_t *tools)
{
	register_tool(tools, "list_subsystem_types",
		"List the engine-defined subsystem types. These are the values that appear "
		"in the subsystem_type field for certain tools which return subsystem information.",
		json_object());
}

static void register_list_defined_ai_goals(json_t *tools)
{
	register_tool(tools, "list_defined_ai_goals",
		"List all of the AI goals that can be assigned to AI-controlled ships "
		"(in mission files, ai-* SEXPs, and the per-ship-type +Valid goals: list "
		"in objecttypes.tbl). The goals a particular ship type accepts are a "
		"subset of these; this tool just enumerates the universe of goals.",
		json_object());
}

static void register_list_defined_player_orders(json_t *tools)
{
	register_tool(tools, "list_defined_player_orders",
		"List all of the player orders defined for this mod (e.g. \"Destroy my "
		"target\", \"Form on my wing\"). Each entry has a parse_name (used in "
		"mission files and objecttypes.tbl) and a hud_name (the display string "
		"shown to the player). The set of orders a particular ship will accept "
		"is governed by its ship type and can be customized per ship.",
		json_object());
}

static void register_list_ai_profiles(json_t *tools)
{
	register_tool(tools, "list_ai_profiles",
		"List all AI profiles defined in ai_profiles.tbl. "
		"AI profiles control AI behavior parameters for the mission. "
		"Returns each profile's name and whether it is the default.",
		json_object());
}

static void register_list_sound_environment_presets(json_t *tools)
{
	register_tool(tools, "list_sound_environment_presets",
		"List all sound environment presets available for mission audio. "
		"These are EAX/EFX reverb environments (e.g. Generic, Hangar, Underwater). "
		"Returns each environment's name.",
		json_object());
}

static void register_list_soundtracks(json_t *tools)
{
	register_tool(tools, "list_soundtracks",
		"List all event music soundtracks defined in music.tbl. "
		"Soundtracks control the in-mission music (battle, arrival, victory cues, etc.). "
		"Returns each soundtrack's name.",
		json_object());
}

static void register_list_menu_music(json_t *tools)
{
	register_tool(tools, "list_menu_music",
		"List all menu/briefing music tracks defined in music.tbl. "
		"These are spooled music entries used for briefing, debriefing, and fiction viewer screens. "
		"Returns each track's name.",
		json_object());
}

static void register_list_icon_types(json_t *tools)
{
	register_tool(tools, "list_icon_types",
		"List all briefing icon types (e.g. \"Fighter Wing\", \"Cargo\", \"Capital\", \"Jump Node\"). "
		"Icon types determine the symbol drawn for an icon on the briefing map. "
		"Returns the type names in engine order; a type's position in this list is its "
		"numeric value in the mission file.",
		json_object());
}

static void register_list_mission_flags(json_t *tools)
{
	register_tool(tools, "list_mission_flags",
		"List all mission flags that can be set in Mission Specs. "
		"Returns each flag's name (as used in the mission file) and description.",
		json_object());
}

static void register_list_ship_flags(json_t *tools)
{
	register_tool(tools, "list_ship_flags",
		"List all ship flags that can be set in the mission file. "
		"Returns each flag's name (as used in the mission file) and description.",
		json_object());
}

static void register_list_wing_flags(json_t *tools)
{
	register_tool(tools, "list_wing_flags",
		"List all wing flags that can be set in the mission file. "
		"Returns each flag's name (as used in the mission file) and description.",
		json_object());
}

static void register_list_wing_formations(json_t *tools)
{
	register_tool(tools, "list_wing_formations",
		"List all wing formations that can be set in the mission file. "
		"A wing formation describes the relative positions of wingmen around the wing "
		"leader (who is implicitly at the origin and therefore not listed: the first "
		"formation position refers to the second ship, the second formation position "
		"refers to the third ship, etc).",
		json_object());
}

static void register_list_scripting_elements(json_t *tools)
{
	json_t *props = json_object();
	add_string_enum_prop(props, "element_type",
		"Filter by element type. Omit to list both.",
		{ "library", "class" });
	add_string_prop(props, "search",
		"Fuzzy search against element names. Results are sorted by match quality.");
	register_tool(tools, "list_scripting_elements",
		"List all scripting API libraries and classes with summary info (name, shortName, "
		"type, description, child count). Use this to discover available namespaces and "
		"types before drilling into specifics with get_scripting_element. "
		"Use get_reference_note with topic 'scripts' for an overview of the scripting system. "
		"NOTE: Although the scripting documentation cache is proactively built as soon as the MCP server is initialized, "
		"the first call to any scripting-related tool may need to wait up to 60 seconds for it to complete.",
		props);
}

static void register_get_scripting_element(json_t *tools)
{
	register_tool_with_required_string(tools, "get_scripting_element",
		"Get full details of a scripting library or class, including all its children "
		"(functions, properties, operators). Matches by name or shortName, case-insensitive. "
		"NOTE: Although the scripting documentation cache is proactively built as soon as the MCP server is initialized, "
		"the first call to any scripting-related tool may need to wait up to 60 seconds for it to complete.",
		"name", "Name or shortName of the element (e.g. \"Mission\", \"mn\", \"ship\")");
}

static void register_search_scripting_children(json_t *tools)
{
	json_t *props = json_object();
	add_string_prop(props, "search",
		"Fuzzy search against child names. Results are sorted by match quality.");
	add_string_enum_prop(props, "child_type",
		"Filter by child type.",
		{ "function", "property", "operator" });
	register_tool(tools, "search_scripting_children",
		"Search for functions, properties, or operators across all scripting libraries "
		"and classes. Returns matches with parent context. At least one of `search` or "
		"`child_type` must be supplied (rejected otherwise). "
		"NOTE: Although the scripting documentation cache is proactively built as soon as the MCP server is initialized, "
		"the first call to any scripting-related tool may need to wait up to 60 seconds for it to complete.",
		props);
}

static void register_list_scripting_hooks(json_t *tools)
{
	json_t *props = json_object();
	add_string_prop(props, "name",
		"Get a specific hook by exact name (case-insensitive). Returns full details "
		"including hookVars and conditions. Omit to list all hooks as summaries.");
	add_string_prop(props, "search",
		"Fuzzy search against hook names. Results are sorted by match quality.");
	add_bool_prop(props, "overridable",
		"Filter to only overridable (true) or non-overridable (false) hooks.");
	register_tool(tools, "list_scripting_hooks",
		"List scripting hooks (actions) that fire at engine events. Without 'name', "
		"returns summaries. With 'name', returns full hook details including typed "
		"hookVars and conditions. "
		"NOTE: Although the scripting documentation cache is proactively built as soon as the MCP server is initialized, "
		"the first call to any scripting-related tool may need to wait up to 60 seconds for it to complete.",
		props);
}

static void register_list_scripting_enums(json_t *tools)
{
	json_t *props = json_object();
	add_string_prop(props, "search",
		"Fuzzy search against enum names. Results are sorted by match quality.");
	register_tool(tools, "list_scripting_enums",
		"List all scripting enumeration constants with their integer values. "
		"NOTE: Although the scripting documentation cache is proactively built as soon as the MCP server is initialized, "
		"the first call to any scripting-related tool may need to wait up to 60 seconds for it to complete.",
		props);
}

static void register_get_scripting_misc(json_t *tools)
{
	json_t *props = json_object();
	add_string_enum_prop(props, "section",
		"Which section to return.",
		scripting_misc_sections);
	json_t *req = json_array();
	json_array_append_new(req, json_string("section"));
	register_tool(tools, "get_scripting_misc",
		"Get miscellaneous scripting API sections: 'conditions' (hook condition types), "
		"'options' (engine options), or 'globalVars' (global hook variables). "
		"NOTE: Although the scripting documentation cache is proactively built as soon as the MCP server is initialized, "
		"the first call to any scripting-related tool may need to wait up to 60 seconds for it to complete.",
		props, req);
}

static void register_get_root_paths(json_t *tools)
{
	register_tool(tools, "get_root_paths",
		"Returns an array of all root directory paths known to the game engine, "
		"including the game root, user root, and any mod directories, in search order. Each entry "
		"has a 'label' (e.g., 'game_root', 'user_primary_mod') and an absolute 'path'. When no mod "
		"is active the roots themselves serve as the primary mod, and are labelled that way.",
		json_object());
}

// ---------------------------------------------------------------------------
// Tool handlers
// ---------------------------------------------------------------------------

static json_t *build_ship_type_json(const ship_type_info &st, bool include_details)
{
	json_t *obj = json_object();
	json_object_set_new(obj, "name", json_safe_string(st.name));
	json_object_set_new(obj, "ai_actively_pursues", build_array_with_field(st.ai_actively_pursues, Ship_types, &ship_type_info::name));

	// valid_ai_goals — emit Ai_goal_names entries whose enum is in ai_valid_goals
	json_t *goals = json_array();
	for (int i = 0; i < Num_ai_goals; i++) {
		if (st.ai_valid_goals.contains(Ai_goal_names[i].def))
			json_array_append_new(goals, json_safe_string(Ai_goal_names[i].name));
	}
	json_object_set_new(obj, "valid_ai_goals", goals);

	// valid_player_orders — emit Player_orders[i].parse_name for each index in ai_player_orders
	json_t *player_orders = json_array();
	for (size_t i : st.ai_player_orders) {
		if (i < Player_orders.size())
			json_array_append_new(player_orders, json_safe_string(Player_orders[i].parse_name.c_str()));
	}
	json_object_set_new(obj, "valid_player_orders", player_orders);

	if (!include_details)
		return obj;

	json_t *flags = json_object();
	json_object_set_new(flags, "praise_destruction", json_boolean(st.flags[Ship::Type_Info_Flags::Praise_destruction]));
	json_object_set_new(flags, "target_as_threat", json_boolean(st.flags[Ship::Type_Info_Flags::Target_as_threat]));
	json_object_set_new(flags, "ai_accept_player_orders", json_boolean(st.flags[Ship::Type_Info_Flags::AI_accept_player_orders]));
	json_object_set_new(flags, "ai_auto_attacks", json_boolean(st.flags[Ship::Type_Info_Flags::AI_auto_attacks]));
	json_object_set_new(flags, "ai_attempt_broadside", json_boolean(st.flags[Ship::Type_Info_Flags::AI_attempt_broadside]));
	json_object_set_new(flags, "ai_guards_attack", json_boolean(st.flags[Ship::Type_Info_Flags::AI_guards_attack]));
	json_object_set_new(flags, "ai_can_form_wing", json_boolean(st.flags[Ship::Type_Info_Flags::AI_can_form_wing]));
	json_object_set_new(flags, "ai_protected_on_cripple", json_boolean(st.flags[Ship::Type_Info_Flags::AI_protected_on_cripple]));
	json_object_set_new(obj, "flags", flags);

	json_object_set_new(obj, "ai_cripple_ignores", build_array_with_field(st.ai_cripple_ignores, Ship_types, &ship_type_info::name));

	return obj;
}

static json_t *handle_list_ship_types(json_t * /*arguments*/)
{
	json_t *arr = json_array();
	for (const auto &st : Ship_types)
		json_array_append_new(arr, build_ship_type_json(st, false));
	return make_json_tool_result(arr);
}

static json_t *handle_get_ship_type(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto name = get_required_string(arguments, "name", sink, true);
	if (!name) return err;

	int idx = ship_type_name_lookup(name);
	if (idx < 0)
		return make_not_found_error("Ship type", name);

	return make_json_tool_result(build_ship_type_json(Ship_types[idx], true));
}

// Defined after the ship class handlers below.
static json_t *build_weapon_bank_array(const ship_info &sip, int num_banks,
	const int *bank_weapons, const int *bank_ammo_capacity, int restriction_offset);

static json_t *build_ship_class_json(int sip_idx, bool include_details)
{
	const auto &sip = Ship_info[sip_idx];
	json_t *obj = json_object();

	// Identity (brief)
	json_object_set_new(obj, "name", json_safe_string(sip.name));
	if (sip.has_display_name())
		json_object_set_new(obj, "display_name", json_safe_string(sip.get_display_name()));

	if (sip.species >= 0 && sip.species < (int)Species_info.size())
		json_object_set_new(obj, "species", json_safe_string(Species_info[sip.species].species_name));
	if (sip.class_type >= 0 && sip.class_type < (int)Ship_types.size())
		json_object_set_new(obj, "ship_type", json_safe_string(Ship_types[sip.class_type].name));

	json_object_set_new(obj, "selectable_in_editor", json_boolean(!sip.flags[Ship::Info_Flags::No_fred]));

	if (!include_details)
		return obj;

	// flags
	json_object_set_new(obj, "allowed_for_player", json_boolean(sip.flags[Ship::Info_Flags::Player_ship]));

	// Tech room strings
	{
		json_t* tech = json_object();
		set_optional_string(tech, "role", sip.type_str.c_str(), true);
		set_optional_string(tech, "manufacturer", sip.manufacturer_str.c_str(), true);
		set_optional_string(tech, "description", sip.tech_desc.c_str(), true);
		set_optional_string(tech, "armor", sip.armor_str.c_str(), true);
		set_optional_string(tech, "maneuverability", sip.maneuverability_str.c_str(), true);
		set_optional_string(tech, "ship_length", sip.ship_length.c_str(), true);
		set_optional_string(tech, "gun_mounts", sip.gun_mounts.c_str(), true);
		set_optional_string(tech, "missile_banks", sip.missile_banks.c_str(), true);
		json_object_set_new(obj, "tech_lore", tech);
	}

	// Speeds
	{
		json_t *speeds = json_object();
		json_object_set_new(speeds, "lateral", json_real(sip.max_vel.xyz.x));
		json_object_set_new(speeds, "vertical", json_real(sip.max_vel.xyz.y));
		json_object_set_new(speeds, "forward", json_real(sip.max_vel.xyz.z));
		json_object_set_new(speeds, "backward", json_real(sip.max_rear_vel));
		json_object_set_new(speeds, "afterburner", json_real(sip.afterburner_max_vel.xyz.z));
		json_object_set_new(obj, "max_speeds", speeds);
	}

	// Durability
	json_object_set_new(obj, "max_hull_strength", json_real(sip.max_hull_strength));
	json_object_set_new(obj, "max_shield_strength", json_real(sip.max_shield_strength));

	// Explosion defaults -- ship_info side of the per-instance Special Explosion
	// override.  Fields here are floats; the matching per-ship overrides
	// (special_exp_damage etc.) are stored as ints, so values are int-clamped
	// when the FRED dialog seeds from these defaults.
	{
		json_t *explosion = json_object();
		json_object_set_new(explosion, "inner_radius", json_real(sip.shockwave.inner_rad));
		json_object_set_new(explosion, "outer_radius", json_real(sip.shockwave.outer_rad));
		json_object_set_new(explosion, "damage", json_real(sip.shockwave.damage));
		json_object_set_new(explosion, "blast_force", json_real(sip.shockwave.blast));
		json_object_set_new(explosion, "shockwave_speed", json_real(sip.shockwave.speed));
		json_object_set_new(explosion, "death_roll_base_time_ms", json_integer(sip.death_roll_base_time));
		json_object_set_new(obj, "explosion", explosion);
	}

	// Energy
	json_object_set_new(obj, "power_output", json_real(sip.power_output));
	json_object_set_new(obj, "max_weapon_reserve", json_real(sip.max_weapon_reserve));

	// Afterburner
	json_object_set_new(obj, "afterburner_fuel_capacity", json_real(sip.afterburner_fuel_capacity));

	// Weapons — per-bank details
	json_object_set_new(obj, "primary_banks",
		build_weapon_bank_array(sip, sip.num_primary_banks,
			sip.primary_bank_weapons, sip.primary_bank_ammo_capacity, 0));
	json_object_set_new(obj, "secondary_banks",
		build_weapon_bank_array(sip, sip.num_secondary_banks,
			sip.secondary_bank_weapons, sip.secondary_bank_ammo_capacity, MAX_SHIP_PRIMARY_BANKS));

	// Global allowed weapons
	{
		json_t *aw = json_array();
		json_t *daw = json_array();
		for (const auto &wf : sip.allowed_weapons.weapon_and_flags) {
			if (wf.first >= 0 && wf.first < weapon_info_size()) {
				if (wf.second & REGULAR_WEAPON)
					json_array_append_new(aw, json_safe_string(Weapon_info[wf.first].name));
				if (wf.second & DOGFIGHT_WEAPON)
					json_array_append_new(daw, json_safe_string(Weapon_info[wf.first].name));
			}
		}
		json_object_set_new(obj, "allowed_weapons", aw);
		json_object_set_new(obj, "allowed_dogfight_weapons", daw);
	}

	// Countermeasures
	if (sip.cmeasure_type >= 0 && sip.cmeasure_type < weapon_info_size())
		json_object_set_new(obj, "countermeasure_type", json_safe_string(Weapon_info[sip.cmeasure_type].name));
	json_object_set_new(obj, "countermeasure_max", json_integer(sip.cmeasure_max));

	// Score
	json_object_set_new(obj, "kill_score", json_integer(sip.score));

	// Classification helpers
	auto size_classification = "unspecified";
	if (sip.is_huge_ship())
		size_classification = "huge";
	else if (sip.is_big_ship())
		size_classification = "big";
	else if (sip.is_small_ship())
		size_classification = "small";
	json_object_set_new(obj, "size_classification", json_string(size_classification));
	json_object_set_new(obj, "can_move_under_its_own_power", json_boolean(sip.is_flyable()));
	json_object_set_new(obj, "is_fighter_or_bomber", json_boolean(sip.is_fighter_bomber()));

	return obj;
}

static json_t *handle_list_ship_classes(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);

	// Optional filters
	auto filter_species = get_optional_string(arguments, "species", sink);
	auto filter_type    = get_optional_string(arguments, "ship_type", sink);
	if (err) return err;

	int filter_species_idx = -1;
	if (filter_species) {
		filter_species_idx = species_info_lookup(filter_species);
		if (filter_species_idx < 0)
			return make_not_found_error("Species", filter_species);
	}

	int filter_type_idx = -1;
	if (filter_type) {
		filter_type_idx = ship_type_name_lookup(filter_type);
		if (filter_type_idx < 0)
			return make_not_found_error("Ship type", filter_type);
	}

	json_t *arr = json_array();
	for (int i = 0; i < ship_info_size(); i++) {
		const auto &sip = Ship_info[i];

		if (filter_species_idx >= 0 && sip.species != filter_species_idx)
			continue;
		if (filter_type_idx >= 0 && sip.class_type != filter_type_idx)
			continue;

		json_array_append_new(arr, build_ship_class_json(i, false));
	}

	return make_json_tool_result(arr);
}

// Build a JSON array describing weapon banks. restriction_offset is the base index
// into sip.restricted_loadout_flag / allowed_bank_restricted_weapons for this bank set
// (0 for primary banks, MAX_SHIP_PRIMARY_BANKS for secondary banks).
static json_t *build_weapon_bank_array(const ship_info &sip, int num_banks,
	const int *bank_weapons, const int *bank_ammo_capacity, int restriction_offset)
{
	json_t *banks = json_array();
	for (int b = 0; b < num_banks; b++) {
		json_t *bank_obj = json_object();
		json_object_set_new(bank_obj, "index", json_integer(b));

		int wi = bank_weapons[b];
		if (wi >= 0 && wi < weapon_info_size())
			json_object_set_new(bank_obj, "default_weapon", json_safe_string(Weapon_info[wi].name));
		else
			json_object_set_new(bank_obj, "default_weapon", json_string("(none)"));

		json_object_set_new(bank_obj, "capacity_in_ammo_units", json_integer(bank_ammo_capacity[b]));

		int ri = restriction_offset + b;
		std::array<std::tuple<int, const char*, const char*>, 2> restriction_types = { {
			{ REGULAR_WEAPON, "restricted", "allowed_weapons" },
			{ DOGFIGHT_WEAPON, "restricted_dogfight", "allowed_dogfight_weapons" }
		} };
		for (auto &rt : restriction_types) {
			auto flag = std::get<0>(rt);
			auto tag = std::get<1>(rt);
			auto bag = std::get<2>(rt);
			bool has_restriction = (ri < (int)sip.restricted_loadout_flag.size()) && (sip.restricted_loadout_flag[ri] & flag);
			json_object_set_new(bank_obj, tag, json_boolean(has_restriction));
			if (has_restriction && (ri < (int)sip.allowed_bank_restricted_weapons.size())) {
				json_t *rw = json_array();
				for (const auto &wf : sip.allowed_bank_restricted_weapons[ri].weapon_and_flags) {
					if ((wf.second & flag) && wf.first >= 0 && wf.first < weapon_info_size())
						json_array_append_new(rw, json_safe_string(Weapon_info[wf.first].name));
				}
				json_object_set_new(bank_obj, bag, rw);
			}
		}

		json_array_append_new(banks, bank_obj);
	}
	return banks;
}

static json_t *handle_get_ship_class(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto name = get_required_string(arguments, "name", sink, true);
	if (!name) return err;

	int idx = ship_info_lookup(name);
	if (idx < 0)
		return make_not_found_error("Ship class", name);

	return make_json_tool_result(build_ship_class_json(idx, true));
}

static json_t *build_weapon_class_json(int wip_idx, bool include_details)
{
	const auto &wip = Weapon_info[wip_idx];
	json_t *obj = json_object();

	// Identity (brief)
	json_object_set_new(obj, "name", json_safe_string(wip.name));
	if (wip.has_display_name())
		json_object_set_new(obj, "display_name", json_safe_string(wip.get_display_name()));
	json_object_set_new(obj, "subtype", json_string(weapon_category_str(wip)));

	json_object_set_new(obj, "selectable_in_editor", json_boolean(!wip.wi_flags[Weapon::Info_Flags::No_fred] && !wip.wi_flags[Weapon::Info_Flags::Child]));

	if (!include_details)
		return obj;

	// Loadout and Tech screen strings
	{
		json_t* loadout = json_object();
		set_optional_string(loadout, "title", wip.title, true);
		set_optional_string(loadout, "description", wip.desc.c_str(), true);
		json_object_set_new(obj, "loadout_ui", loadout);

		json_t* tech = json_object();
		set_optional_string(tech, "title", wip.tech_title, true);
		set_optional_string(tech, "description", wip.tech_desc.c_str(), true);
		json_object_set_new(obj, "tech_lore", tech);
	}

	// Performance — computed stats from weapon_get_stats
	{
		static const char *stat_keys[] = {
			"max_speed", "standard_range",
			"damage_hull", "dps_hull", "damage_shield", "dps_shield",
			"damage_subsystem", "dps_subsystem",
			"energy_consumption_rate", "fire_interval", "fire_rate",
			"reload_rate", "has_area_effect"
		};

		auto stats = weapon_get_stats(wip);
		for (const char *key : stat_keys) {
			auto it = stats.find(key);
			if (it == stats.end())
				continue;
			if (wip.is_beam() && !stricmp(key, "max_speed"))
				continue;
			if (auto *f = std::get_if<float>(&it->second))
				json_object_set_new(obj, key, json_real(*f));
			else if (auto *b = std::get_if<bool>(&it->second))
				json_object_set_new(obj, key, json_boolean(*b));
		}
	}

	// AI targeting ranges
	json_object_set_new(obj, "ai_max_targeting_range", json_real(wip.weapon_range));
	json_object_set_new(obj, "ai_min_targeting_range", json_real(wip.weapon_min_range));
	json_object_set_new(obj, "ai_preferred_range", json_real(wip.optimum_range));

	if (wip.cargo_size > 0.0f)
		json_object_set_new(obj, "size_in_ammo_units", json_real(wip.cargo_size));

	// Missile-specific
	if (wip.is_secondary()) {
		json_object_set_new(obj, "is_interceptable", json_boolean(wip.is_interceptable()));
		json_object_set_new(obj, "is_homing", json_boolean(wip.is_homing()));
		json_object_set_new(obj, "is_locked_homing", json_boolean(wip.is_locked_homing()));
		if (wip.is_homing()) {
			json_object_set_new(obj, "min_lock_time", json_real(wip.min_lock_time));
			json_object_set_new(obj, "seeker_strength", json_real(wip.seeker_strength));
		}
		json_object_set_new(obj, "swarm_count", json_integer(wip.swarm_count));
	}

	// Beam
	json_object_set_new(obj, "is_beam", json_boolean(wip.is_beam()));

	// EMP
	if (wip.wi_flags[Weapon::Info_Flags::Emp]) {
		json_object_set_new(obj, "emp_intensity", json_real(wip.emp_intensity));
		json_object_set_new(obj, "emp_time", json_real(wip.emp_time));
	}

	// Shockwave
	if (wip.shockwave.speed > 0.0f) {
		json_t *sw = json_object();
		json_object_set_new(sw, "speed", json_real(wip.shockwave.speed));
		json_object_set_new(sw, "inner_radius", json_real(wip.shockwave.inner_rad));
		json_object_set_new(sw, "outer_radius", json_real(wip.shockwave.outer_rad));
		json_object_set_new(sw, "damage", json_real(wip.shockwave.damage));
		json_object_set_new(obj, "shockwave", sw);
	}

	// Flags
	json_object_set_new(obj, "allowed_for_player", json_boolean(wip.wi_flags[Weapon::Info_Flags::Player_allowed]));
	json_object_set_new(obj, "hurts_big_ships", json_boolean(wip.hurts_big_ships()));
	json_object_set_new(obj, "restricted_to_big_ships", json_boolean(wip.wi_flags[Weapon::Info_Flags::Big_only]));

	return obj;
}

static json_t *handle_list_weapon_classes(json_t *arguments)
{
	// Optional category filter.  We use the semantic helpers (is_beam(),
	// is_secondary(), is_non_beam_primary()) instead of the raw subtype field,
	// because most beam weapons have subtype WP_LASER rather than WP_BEAM.
	enum { FILTER_NONE, FILTER_PRIMARY, FILTER_SECONDARY, FILTER_BEAM } filter = FILTER_NONE;
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto st = get_optional_string(arguments, "subtype", sink);
	if (st) {
		if (!check_string_enum(st, subtype_enum_values, "subtype", sink))
			return err;
		if (stricmp(st, "primary") == 0)
			filter = FILTER_PRIMARY;
		else if (stricmp(st, "secondary") == 0)
			filter = FILTER_SECONDARY;
		else
			filter = FILTER_BEAM;
	}

	json_t *arr = json_array();
	for (int i = 0; i < weapon_info_size(); i++) {
		const auto &wip = Weapon_info[i];

		if (filter == FILTER_PRIMARY && !wip.is_non_beam_primary())
			continue;
		if (filter == FILTER_SECONDARY && !wip.is_secondary())
			continue;
		if (filter == FILTER_BEAM && !wip.is_beam())
			continue;

		json_array_append_new(arr, build_weapon_class_json(i, false));
	}

	return make_json_tool_result(arr);
}

static json_t *handle_get_weapon_class(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto name = get_required_string(arguments, "name", sink, true);
	if (!name) return err;

	int idx = weapon_info_lookup(name);
	if (idx < 0)
		return make_not_found_error("Weapon class", name);

	return make_json_tool_result(build_weapon_class_json(idx, true));
}

static json_t *handle_list_species(json_t * /*arguments*/)
{
	json_t *arr = json_array();

	for (size_t i = 0; i < Species_info.size(); i++) {
		const auto &sp = Species_info[i];
		json_t *item = json_object();
		json_object_set_new(item, "name", json_safe_string(sp.species_name));

		if (sp.default_iff >= 0 && sp.default_iff < (int)Iff_info.size())
			json_object_set_new(item, "default_iff", json_safe_string(Iff_info[sp.default_iff].iff_name));

		json_object_set_new(item, "awacs_multiplier", json_real(sp.awacs_multiplier));
		set_optional_string(item, "countermeasure", sp.cmeasure_name, true);
		set_optional_string(item, "support_ship_class", sp.support_ship_name, true);

		json_array_append_new(arr, item);
	}

	return make_json_tool_result(arr);
}

static json_t *handle_list_iffs(json_t * /*arguments*/)
{
	json_t *arr = json_array();

	for (size_t i = 0; i < Iff_info.size(); i++) {
		json_t *item = json_object();
		json_object_set_new(item, "name", json_safe_string(Iff_info[i].iff_name));
		json_array_append_new(arr, item);
	}

	return make_json_tool_result(arr);
}

static json_t *handle_get_iff(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto name = get_required_string(arguments, "name", sink, true);
	if (!name) return err;

	int idx = iff_lookup(name);
	if (idx < 0)
		return make_not_found_error("IFF", name);

	const auto &iff = Iff_info[idx];
	json_t *obj = json_object();

	// Identity
	json_object_set_new(obj, "name", json_safe_string(iff.iff_name));

	// Color (RGB from the non-bright variant)
	{
		color *c = iff_get_color(iff.color_index, 0);
		json_object_set_new(obj, "color", build_color_json(*c));
	}

	// Attacks
	{
		json_t *attacks = json_array();
		for (int j = 0; j < (int)Iff_info.size(); j++) {
			if (iff_x_attacks_y(idx, j))
				json_array_append_new(attacks, json_safe_string(Iff_info[j].iff_name));
		}
		json_object_set_new(obj, "attacks", attacks);
	}

	// Flags
	json_object_set_new(obj, "support_allowed", json_boolean(iff.flags & IFFF_SUPPORT_ALLOWED));
	json_object_set_new(obj, "exempt_from_all_teams_at_war", json_boolean(iff.flags & IFFF_EXEMPT_FROM_ALL_TEAMS_AT_WAR));

	return make_json_tool_result(obj);
}

static json_t *handle_list_intel_entries(json_t * /*arguments*/)
{
	json_t *arr = json_array();

	for (int i = 0; i < intel_info_size(); i++) {
		const auto &entry = Intel_info[i];
		json_t *item = json_object();
		json_object_set_new(item, "name", json_safe_string(entry.name));

		json_array_append_new(arr, item);
	}

	return make_json_tool_result(arr);
}

static json_t *handle_get_intel_entry(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto name = get_required_string(arguments, "name", sink, true);
	if (!name) return err;

	int idx = intel_info_lookup(name);
	if (idx < 0)
		return make_not_found_error("Intel entry", name);

	const auto &entry = Intel_info[idx];
	json_t *obj = json_object();
	json_object_set_new(obj, "name", json_safe_string(entry.name));
	json_object_set_new(obj, "lore", json_safe_string(entry.desc.c_str()));

	// Custom data
	if (!entry.custom_data.empty()) {
		json_t *cd = json_object();
		for (const auto &kv : entry.custom_data) {
			json_object_set_new(cd, kv.first.c_str(), json_safe_string(kv.second.c_str()));
		}
		json_object_set_new(obj, "custom_data", cd);
	}

	return make_json_tool_result(obj);
}

static json_t *handle_list_sexp_categories(json_t * /*arguments*/)
{
	json_t *arr = json_array();

	for (size_t m = 0; m < op_menu.size(); m++) {
		json_t *cat = json_object();
		json_object_set_new(cat, "name", json_safe_string(op_menu[m].name.c_str()));

		const char *desc = mcp_get_sexp_category_description(op_menu[m].id);
		if (desc)
			json_object_set_new(cat, "description", json_string(desc));

		// Find subcategories belonging to this category
		json_t *subcats = json_array();
		for (size_t s = 0; s < op_submenu.size(); s++) {
			if (category_of_subcategory(op_submenu[s].id) == op_menu[m].id)
				json_array_append_new(subcats, json_safe_string(op_submenu[s].name.c_str()));
		}
		json_object_set_new(cat, "subcategories", subcats);

		// Count operators in this category
		int count = 0;
		for (size_t i = 0; i < Operators.size(); i++) {
			if (get_category(Operators[i].value) == op_menu[m].id)
				count++;
		}
		json_object_set_new(cat, "operator_count", json_integer(count));

		json_array_append_new(arr, cat);
	}

	// Add extra categories not in op_menu (only if they have operators)
	static const int extra_categories[] = { OP_CATEGORY_NONE };
	for (int extra_id : extra_categories) {
		int count = 0;
		for (size_t i = 0; i < Operators.size(); i++) {
			if (get_category(Operators[i].value) == extra_id)
				count++;
		}
		if (count > 0) {
			json_t *cat = json_object();
			json_object_set_new(cat, "name", json_string(mcp_get_sexp_category_name(extra_id)));

			const char *desc = mcp_get_sexp_category_description(extra_id);
			if (desc)
				json_object_set_new(cat, "description", json_string(desc));

			json_object_set_new(cat, "subcategories", json_array());
			json_object_set_new(cat, "operator_count", json_integer(count));
			json_array_append_new(arr, cat);
		}
	}

	return make_json_tool_result(arr);
}

// Defined after build_argument_types_json below.
static json_t *build_sexp_operator_json(int op_index, bool include_details);

static json_t *handle_list_sexp_operators(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);

	auto filter_category    = get_optional_string(arguments, "category", sink);
	auto filter_subcategory = get_optional_string(arguments, "subcategory", sink);
	auto filter_search      = get_optional_string(arguments, "search", sink);
	if (err) return err;

	// Subcategory requires category (names can appear in multiple categories)
	if (filter_subcategory && !filter_category)
		return make_tool_result("The subcategory filter requires category to also be specified.", true);

	// Resolve category name to ID if filtering
	int filter_category_id = -1;
	if (filter_category) {
		int found_idx = find_item_with_string(op_menu, &op_menu_struct::name, filter_category);
		if (found_idx >= 0)
			filter_category_id = op_menu[found_idx].id;
		// Check extra categories not in op_menu
		if (filter_category_id < 0) {
			if (stricmp(filter_category, "Uncategorized") == 0)
				filter_category_id = OP_CATEGORY_NONE;
		}
		if (filter_category_id < 0)
			return make_tool_result("Category not found. Use list_sexp_categories to see valid names.", true);
	}

	// Resolve subcategory name to ID if filtering
	int filter_subcategory_id = -1;
	if (filter_subcategory) {
		for (size_t i = 0; i < op_submenu.size(); i++) {
			if (stricmp(op_submenu[i].name.c_str(), filter_subcategory) == 0 &&
				category_of_subcategory(op_submenu[i].id) == filter_category_id) {
				filter_subcategory_id = op_submenu[i].id;
				break;
			}
		}
		if (filter_subcategory_id < 0)
			return make_tool_result("Subcategory not found in this category. Use list_sexp_categories to see valid names.", true);
	}

	// Phase 1: collect candidates that pass category/subcategory filters
	SCP_vector<std::pair<size_t, const char *>> candidates;
	for (size_t i = 0; i < Operators.size(); i++) {
		const auto &op = Operators[i];

		if (filter_category_id >= 0 && get_category(op.value) != filter_category_id)
			continue;
		if (filter_subcategory_id >= 0 && get_subcategory(op.value) != filter_subcategory_id)
			continue;

		candidates.emplace_back(i, op.text.c_str());
	}

	// Phase 2: fuzzy search and sort
	auto matches = fuzzy_search_and_sort(candidates, filter_search, Max_operator_length);

	// Build result array
	json_t *arr = json_array();
	for (const auto &match : matches)
		json_array_append_new(arr, build_sexp_operator_json(static_cast<int>(match.first), false));

	return make_json_tool_result(arr);
}

// Populate "argument_types" (and "variadic_argument_types" for variadic ops) on obj.
// For variadic operators (max_args == INT_MAX), detects the repeating cycle and splits
// the fixed prefix from the cycle.  For non-variadic operators, lists all argument types.
static void build_argument_types_json(json_t *obj, int op_index, int min_args, int max_args)
{
	bool is_variadic = (max_args == INT_MAX);

	if (is_variadic) {
		// For variadic operators, separate the fixed prefix from the
		// repeating cycle.  We query enough positions to reliably detect
		// the cycle pattern, then verify it repeats into an extended range.
		//
		// We need at least 8 positions even when min_args is small (e.g. 0)
		// so that we have enough data to detect multi-element cycles.
		int query_count = std::max(min_args * 2, 8);

		// Collect types for positions 0..query_count-1
		SCP_vector<int> types;
		for (int a = 0; a < query_count; a++)
			types.push_back(query_operator_argument_type(op_index, a));

		// Query 2 * query_count additional positions to verify the cycle,
		// ensuring even the largest candidate cycle gets a second-period check.
		int extended_count = 2 * query_count;
		SCP_vector<int> extended_types;
		for (int a = 0; a < extended_count; a++)
			extended_types.push_back(query_operator_argument_type(op_index, query_count + a));

		// Find the cycle length.  The cycle is the smallest L (1..query_count)
		// where the pattern at the tail of types[] repeats into
		// extended_types[].  Specifically, the last L entries of types[]
		// must equal the first L entries of extended_types[], AND for any
		// additional repetitions within types[] the cycle must hold.
		int cycle_len = 0;
		for (int L = 1; L <= query_count; L++) {
			// The cycle covers positions [query_count - L .. query_count - 1].
			// Verify it repeats at [query_count .. query_count + L - 1].
			bool match = true;
			for (int i = 0; i < L; i++) {
				if (types[query_count - L + i] != extended_types[i]) {
					match = false;
					break;
				}
			}
			if (!match)
				continue;

			// Verify the cycle is self-consistent within types[] —
			// i.e., for the cycle region, type[a] == type[a - L]
			int prefix_len = query_count - L;
			for (int a = prefix_len + L; a < query_count; a++) {
				if (types[a] != types[a - L]) {
					match = false;
					break;
				}
			}
			if (!match)
				continue;

			// Verify a second period in extended_types to guard
			// against a coincidental single-period boundary match
			for (int i = 0; i < L; i++) {
				if (extended_types[i] != extended_types[L + i]) {
					match = false;
					break;
				}
			}
			if (!match)
				continue;

			cycle_len = L;
			break;
		}

		bool cycle_found = (cycle_len > 0);

		if (cycle_found) {
			int prefix_len = query_count - cycle_len;

			// The cycle may begin earlier than query_count - cycle_len.
			// Walk backwards in full-cycle steps while the prefix tail
			// matches the cycle.
			while (prefix_len >= cycle_len) {
				bool matches = true;
				for (int i = 0; i < cycle_len; i++) {
					if (types[prefix_len - cycle_len + i] != types[prefix_len + i]) {
						matches = false;
						break;
					}
				}
				if (!matches)
					break;
				prefix_len -= cycle_len;
			}

			// Fine-tune: the prefix may end partway through a cycle
			// period.  Trim one position at a time if it matches.
			while (prefix_len > 0 && types[prefix_len - 1] == types[prefix_len - 1 + cycle_len]) {
				prefix_len--;
			}

			// Fixed prefix (argument_types)
			json_t *arg_types = json_array();
			for (int a = 0; a < prefix_len; a++)
				json_array_append_new(arg_types, json_string(opf_to_name(types[a])));
			json_object_set_new(obj, "argument_types", arg_types);

			// Repeating group (variadic_argument_types) — emit exactly one cycle
			json_t *var_types = json_array();
			for (int a = prefix_len; a < prefix_len + cycle_len; a++)
				json_array_append_new(var_types, json_string(opf_to_name(types[a])));
			json_object_set_new(obj, "variadic_argument_types", var_types);
		} else {
			// No cycle detected — emit only the min_args types as argument_types
			json_t *arg_types = json_array();
			for (int a = 0; a < min_args; a++)
				json_array_append_new(arg_types, json_string(opf_to_name(types[a])));
			json_object_set_new(obj, "argument_types", arg_types);
		}
	} else {
		// Non-variadic: just list all argument types
		json_t *arg_types = json_array();
		for (int a = 0; a < max_args; a++) {
			int atype = query_operator_argument_type(op_index, a);
			if (atype == OPF_NONE)
				break;
			json_array_append_new(arg_types, json_string(opf_to_name(atype)));
		}
		json_object_set_new(obj, "argument_types", arg_types);
	}
}

static json_t *build_sexp_operator_json(int op_index, bool include_details)
{
	const auto &op = Operators[op_index];
	json_t *obj = json_object();

	// Identity (brief)
	json_object_set_new(obj, "name", json_safe_string(op.text.c_str()));
	json_object_set_new(obj, "min_args", json_integer(op.min));
	json_object_set_new(obj, "max_args", json_integer(op.max == INT_MAX ? -1 : op.max));

	int cat_id = get_category(op.value);
	json_object_set_new(obj, "category", json_string(mcp_get_sexp_category_name(cat_id)));

	if (!include_details)
		return obj;

	// Subcategory
	int subcat_id = get_subcategory(op.value);
	if (subcat_id != OP_SUBCATEGORY_NONE) {
		// Find subcategory name in op_submenu
		int found_idx = find_item_with_field(op_submenu, &op_menu_struct::id, subcat_id);
		if (found_idx >= 0)
			json_object_set_new(obj, "subcategory", json_safe_string(op_submenu[found_idx].name.c_str()));
	}

	// Dynamic SEXP flag
	json_object_set_new(obj, "is_dynamic", json_boolean(sexp::get_dynamic_sexp(op.value) != nullptr));

	// Return type
	int ret = query_operator_return_type(op.value);
	json_object_set_new(obj, "return_type", json_string(opr_to_name(ret)));

	// Help text
	int help_idx = find_item_with_field(Sexp_help, &sexp_help_struct::id, op.value);
	if (help_idx >= 0)
		json_object_set_new(obj, "help", json_safe_string(Sexp_help[help_idx].help.c_str()));

	// Argument types
	build_argument_types_json(obj, op_index, op.min, op.max);

	return obj;
}

static json_t *handle_get_sexp_operator(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto name = get_required_string(arguments, "name", sink, true);
	if (!name) return err;

	// Find operator by name
	int op_index = find_item_with_string(Operators, &sexp_oper::text, name);
	if (op_index < 0)
		return make_not_found_error("SEXP operator", name);

	return make_json_tool_result(build_sexp_operator_json(op_index, true));
}

// ---------------------------------------------------------------------------
// Config file loading helper
// ---------------------------------------------------------------------------

// Load a file from the mod's data/config directory.  If try_defaults is true,
// falls back to the built-in default embedded in the executable.  Returns the
// file content as a string, or an empty string on failure.
//
// Main thread only (cfile has global state the main thread uses freely) --
// called from mcp_reference_tools_init() before the server starts.
static SCP_string load_config_file(const char *filename, bool try_defaults)
{
	SCP_string content;

	if (cf_exists_full(filename, CF_TYPE_CONFIG)) {
		CFILE *fp = cfopen(filename, "rt", CF_TYPE_CONFIG);
		if (fp) {
			int len = cfilelength(fp);
			content.resize(len);		// expand to fit expected data
			int read_len = cfread(content.data(), 1, len, fp);
			content.resize(read_len);	// trim trailing null bytes
			cfclose(fp);
		}
	}

	if (content.empty() && try_defaults) {
		auto def = defaults_get_file(filename);
		if (def.data)
			content.assign(reinterpret_cast<const char *>(def.data), def.size);
	}

	return content;
}

// ---------------------------------------------------------------------------
// get_mod_info — mod context for AI agents
// ---------------------------------------------------------------------------

// Loaded eagerly by mcp_reference_tools_init(); immutable afterwards.
static SCP_string mod_info_content;

static json_t *handle_get_mod_info(json_t * /*arguments*/)
{
	if (mod_info_content.empty())
		return make_tool_result(
			"No MOD_INFO.md was provided for this mod. No mod-specific context is available.");

	return make_tool_result(mod_info_content.c_str());
}

// ---------------------------------------------------------------------------
// Reference notes — domain knowledge for AI agents
// ---------------------------------------------------------------------------

// Loaded eagerly by mcp_reference_tools_init() on the main thread; immutable
// afterwards.  Workers may read the tree, but must copy values out with
// json_deep_copy (see thread safety note at the top of this file).
static json_t *reference_notes_cache = nullptr;

// Parse the notes file into the cache.  Main thread only (cfile), called
// once from mcp_reference_tools_init().
static void load_reference_notes()
{
	SCP_string content = load_config_file("mcp_reference_notes.json", true);
	if (content.empty())
		return;

	json_error_t err;
	json_t *root = json_loads(content.c_str(), 0, &err);
	if (!root) {
		mprintf(("MCP: Failed to parse mcp_reference_notes.json: %s (line %d)\n", err.text, err.line));
		return;
	}

	reference_notes_cache = root;
}

// Returns a borrowed reference to the cached notes array (or nullptr if the
// file was missing or malformed).  Caller must NOT call json_decref on it.
static json_t *get_reference_notes()
{
	return reference_notes_cache;
}

static json_t *handle_list_reference_notes(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);

	auto filter_category = get_optional_string(arguments, "category", sink);
	auto filter_search = get_optional_string(arguments, "search", sink);
	if (err) return err;

	json_t *notes = get_reference_notes();
	if (!notes)
		return make_tool_result("Failed to load reference notes.", true);

	if (!json_is_array(notes))
		return make_tool_result("Reference notes file has invalid format (expected JSON array).", true);

	// Phase 1: collect candidates that pass category filter
	SCP_vector<std::pair<size_t, const char *>> candidates;
	size_t index;
	json_t *entry;
	json_array_foreach(notes, index, entry) {
		if (filter_category && filter_category[0]) {
			auto cat = json_string_value(json_object_get(entry, "category"));
			if (!cat || stricmp(filter_category, cat) != 0)
				continue;
		}
		auto topic = json_string_value(json_object_get(entry, "topic"));
		candidates.emplace_back(index, topic);
	}

	// Phase 2: fuzzy search and sort
	auto matches = fuzzy_search_and_sort(candidates, filter_search);

	// Build result array
	json_t *arr = json_array();
	for (const auto &match : matches) {
		json_t *e = json_array_get(notes, match.first);
		json_t *item = json_object();
		// json_deep_copy, not json_copy: the notes tree is shared across
		// worker threads and jansson refcounts are not atomic
		json_object_set_new(item, "category", json_deep_copy(json_object_get(e, "category")));
		json_object_set_new(item, "topic", json_deep_copy(json_object_get(e, "topic")));
		json_object_set_new(item, "description", json_deep_copy(json_object_get(e, "description")));
		json_array_append_new(arr, item);
	}
	return make_json_tool_result(arr);
}

static json_t *handle_get_reference_note(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto topic = get_required_string(arguments, "topic", sink, true);
	if (!topic) return err;

	json_t *notes = get_reference_notes();
	if (!notes)
		return make_tool_result("Failed to load reference notes.", true);

	if (!json_is_array(notes))
		return make_tool_result("Reference notes file has invalid format (expected JSON array).", true);

	// Look up the requested topic (case-insensitive)
	size_t index;
	json_t *entry;
	json_array_foreach(notes, index, entry) {
		const char *t = json_string_value(json_object_get(entry, "topic"));
		if (t && stricmp(topic, t) == 0) {
			json_t *obj = json_object();
			// json_deep_copy, not json_copy: a shallow copy of see_also would
			// incref its members, racing with other workers (non-atomic refcounts)
			json_object_set_new(obj, "topic", json_deep_copy(json_object_get(entry, "topic")));
			json_object_set_new(obj, "description", json_deep_copy(json_object_get(entry, "description")));
			json_object_set_new(obj, "see_also", json_deep_copy(json_object_get(entry, "see_also")));
			json_object_set_new(obj, "text", json_deep_copy(json_object_get(entry, "text")));
			return make_json_tool_result(obj);
		}
	}

	return make_tool_result("Topic not found. Use list_reference_notes to see available topics.", true);
}

static json_t *handle_get_sexp_argument_type(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);

	auto name = get_optional_string(arguments, "name", sink);
	if (err) return err;

	// List all types if no name given
	if (!name) {
		json_t *arr = json_array();
		for (auto t = Opf_type_info; t->name; t++) {
			json_t *item = json_object();
			json_object_set_new(item, "name", json_string(t->name));
			json_object_set_new(item, "description", json_string(t->description));
			json_array_append_new(arr, item);
		}
		return make_json_tool_result(arr);
	}

	auto info = find_named_info(Opf_type_info, name);
	if (!info)
		return make_tool_result("Unknown argument type. Call get_sexp_argument_type without arguments to list all types.", true);

	json_t *obj = json_object();
	json_object_set_new(obj, "name", json_string(info->name));
	json_object_set_new(obj, "description", json_string(info->description));

	json_t *accepts = json_array();
	if (info->accepts) {
		for (const char **a = info->accepts; *a; a++)
			json_array_append_new(accepts, json_string(*a));
	}
	json_object_set_new(obj, "accepts", accepts);

	if (info->notes)
		json_object_set_new(obj, "notes", json_string(info->notes));

	return make_json_tool_result(obj);
}

static json_t *handle_get_sexp_return_type(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);

	auto name = get_optional_string(arguments, "name", sink);
	if (err) return err;

	// List all types if no name given
	if (!name) {
		json_t *arr = json_array();
		for (auto t = Opr_type_info; t->name; t++) {
			json_t *item = json_object();
			json_object_set_new(item, "name", json_string(t->name));
			json_object_set_new(item, "description", json_string(t->description));
			json_array_append_new(arr, item);
		}
		return make_json_tool_result(arr);
	}

	// Look up the type
	auto info = find_named_info(Opr_type_info, name);
	if (!info)
		return make_tool_result("Unknown return type. Call get_sexp_return_type without arguments to list all types.", true);

	json_t *obj = json_object();
	json_object_set_new(obj, "name", json_string(info->name));
	json_object_set_new(obj, "description", json_string(info->description));

	json_t *compat = json_array();
	if (info->compatible_with) {
		for (const char **c = info->compatible_with; *c; c++)
			json_array_append_new(compat, json_string(*c));
	}
	json_object_set_new(obj, "compatible_with", compat);

	return make_json_tool_result(obj);
}

// ---------------------------------------------------------------------------
// get_ship_class_model_details / list_ship_class_dockpoints
//
// Polymodel data may be freed by the main thread at any time (mission load
// calls model_free_all), so everything that touches a polymodel runs on the
// main thread: the worker-side handlers probe the JSON cache and otherwise
// marshal the call via REFERENCE_TOOL.  The main-thread handlers load the
// model if needed, build the JSON, cache it, and unload the model again --
// all within one marshaled call, so a worker timeout cannot orphan a load.
// ---------------------------------------------------------------------------

extern void find_adjusted_dockpoint_info(vec3d *global_dock_point, matrix *global_dock_orient, object *objp, polymodel *pm, int submodel, int dock_index);

// Build one docking-bay entry: name, dock_types, position, normal, and
// optionally the spline path names.  Main thread only (reads polymodel).
static json_t *build_dock_entry_json(polymodel *pm, int d, bool include_spline_paths)
{
	const auto &bay = pm->docking_bays[d];
	json_t *dock_obj = json_object();

	json_object_set_new(dock_obj, "name", json_safe_string(bay.name));

	// Type flags as array of strings
	json_t *type_arr = json_array();
	if (bay.type_flags & DOCK_TYPE_CARGO)
		json_array_append_new(type_arr, json_string("cargo"));
	if (bay.type_flags & DOCK_TYPE_REARM)
		json_array_append_new(type_arr, json_string("rearm"));
	if (bay.type_flags & DOCK_TYPE_GENERIC)
		json_array_append_new(type_arr, json_string("generic"));
	json_object_set_new(dock_obj, "dock_types", type_arr);

	// Slot position and normal
	vec3d local_dock_point;
	matrix local_dock_orient;
	find_adjusted_dockpoint_info(&local_dock_point, &local_dock_orient, nullptr, pm, -1, d);
	json_object_set_new(dock_obj, "position", build_vec3d_json(local_dock_point));
	json_object_set_new(dock_obj, "normal", build_vec3d_json(local_dock_orient.vec.uvec));

	if (include_spline_paths) {
		json_t *spline_names = json_array();
		for (int sp = 0; sp < bay.num_spline_paths; sp++) {
			int spline_idx = bay.splines[sp];
			if (spline_idx >= 0 && spline_idx < pm->n_paths)
				json_array_append_new(spline_names, json_safe_string(pm->paths[spline_idx].name));
		}
		json_object_set_new(dock_obj, "path_names", spline_names);
	}

	return dock_obj;
}

// Ensure the ship class's model is loaded, returning the polymodel (or null
// with an error in the sink).  Sets we_loaded so the caller can unload
// afterwards.  Main thread only.
static polymodel *main_thread_acquire_model(ship_info &sip, bool &we_loaded, McpErrorSink &sink)
{
	we_loaded = false;
	if (sip.model_num < 0) {
		int model_num = model_load(&sip, false);
		if (model_num < 0) {
			sink.set_error("Failed to load model for %s", sip.name);
			return nullptr;
		}
		sip.model_num = model_num;
		we_loaded = true;
	}

	polymodel *pm = model_get(sip.model_num);
	if (!pm) {
		sink.set_error("Model data unavailable for %s", sip.name);
		if (we_loaded) {
			model_unload(sip.model_num);
			we_loaded = false;
		}
	}
	return pm;
}

// Build the full model-details JSON for a ship class whose model is loaded.
// Main thread only (reads polymodel).
static json_t *build_model_details_json(int sip_idx, polymodel *pm)
{
	const auto &sip = Ship_info[sip_idx];

	json_t *obj = json_object();
	json_object_set_new(obj, "name", json_safe_string(sip.name));

	// Bounding box dimensions
	json_object_set_new(obj, "bounding_box_min", build_vec3d_json(pm->mins));
	json_object_set_new(obj, "bounding_box_max", build_vec3d_json(pm->maxs));

	// Helper: build a JSON array of firing point objects with standardized
	// { "position": ..., "normal": ... } format.  For hull-mounted banks,
	// each point has its own normal; for turrets, a shared normal is used.
	// Points stored relative to a submodel (turret firing points) are
	// accumulated up the parent chain to the model frame; pass -1 for points
	// that are already model-frame (hull banks).
	auto build_firing_points = [pm](const vec3d *points, const vec3d *normals,
	                              const vec3d *shared_normal, int count, int submodel_num) -> json_t * {
		json_t *arr = json_array();
		for (int i = 0; i < count; i++) {
			vec3d pos;
			model_local_to_global_point(&pos, &points[i], pm, submodel_num);
			json_t *fp = json_object();
			json_object_set_new(fp, "position", build_vec3d_json(pos));
			json_object_set_new(fp, "normal",
				build_vec3d_json(normals ? normals[i] : *shared_normal));
			json_array_append_new(arr, fp);
		}
		return arr;
	};

	// Primary weapon banks (hull-mounted, not counting turrets)
	{
		json_t *banks = json_array();
		for (int g = 0; g < pm->n_guns; g++) {
			const auto &bank = pm->gun_banks[g];
			json_t *bank_obj = json_object();
			json_object_set_new(bank_obj, "firing_points",
				build_firing_points(bank.pnt, bank.norm, nullptr, bank.num_slots, -1));
			json_array_append_new(banks, bank_obj);
		}
		json_object_set_new(obj, "primary_weapon_banks", banks);
	}

	// Secondary weapon banks (hull-mounted, not counting turrets)
	{
		json_t *banks = json_array();
		for (int m = 0; m < pm->n_missiles; m++) {
			const auto &bank = pm->missile_banks[m];
			json_t *bank_obj = json_object();
			json_object_set_new(bank_obj, "firing_points",
				build_firing_points(bank.pnt, bank.norm, nullptr, bank.num_slots, -1));
			json_array_append_new(banks, bank_obj);
		}
		json_object_set_new(obj, "secondary_weapon_banks", banks);
	}

	// Docking bays
	{
		json_t *docks = json_array();
		for (int d = 0; d < pm->n_docks; d++)
			json_array_append_new(docks, build_dock_entry_json(pm, d, true));
		json_object_set_new(obj, "docking_bays", docks);
	}

	// Paths
	{
		json_t *paths = json_array();
		for (int p = 0; p < pm->n_paths; p++) {
			const auto &path = pm->paths[p];
			json_t *path_obj = json_object();

			json_object_set_new(path_obj, "name", json_safe_string(path.name));

			// Build used_by object identifying which consumer(s) use this path
			{
				json_t *used_by = json_object();

				// Check subsystems
				for (int s = 0; s < sip.n_subsystems; s++) {
					if (sip.subsystems[s].path_num == p) {
						json_object_set_new(used_by, "subsystem", json_safe_string(sip.subsystems[s].subobj_name));
						break;
					}
				}

				// Check docking bays
				for (int d = 0; d < pm->n_docks; d++) {
					const auto &bay = pm->docking_bays[d];
					for (int sp = 0; sp < bay.num_spline_paths; sp++) {
						if (bay.splines[sp] == p) {
							json_object_set_new(used_by, "dockpoint", json_safe_string(bay.name));
							break;
						}
					}
				}

				// Check hangar bay
				if (pm->ship_bay) {
					for (int b = 0; b < pm->ship_bay->num_paths; b++) {
						if (pm->ship_bay->path_indexes[b] == p) {
							json_object_set_new(used_by, "hangar_bay", json_true());
							break;
						}
					}
				}

				if (json_object_size(used_by) > 0)
					json_object_set_new(path_obj, "used_by", used_by);
				else
					json_decref(used_by);
			}

			// Vertices
			json_t *verts = json_array();
			for (int v = 0; v < path.nverts; v++) {
				const auto &vert = path.verts[v];
				json_t *vert_obj = json_object();

				json_object_set_new(vert_obj, "position", build_vec3d_json(vert.pos));

				json_object_set_new(vert_obj, "radius", json_real(vert.radius));

				json_array_append_new(verts, vert_obj);
			}
			json_object_set_new(path_obj, "vertices", verts);

			json_array_append_new(paths, path_obj);
		}
		json_object_set_new(obj, "paths", paths);
	}

	// Hangar bay path names
	if (pm->ship_bay && pm->ship_bay->num_paths > 0) {
		json_t *bay_path_names = json_array();
		for (int b = 0; b < pm->ship_bay->num_paths; b++) {
			int path_idx = pm->ship_bay->path_indexes[b];
			if (path_idx >= 0 && path_idx < pm->n_paths)
				json_array_append_new(bay_path_names, json_safe_string(pm->paths[path_idx].name));
		}
		json_object_set_new(obj, "hangar_bay_path_names", bay_path_names);
	}

	// Subsystems (model is loaded at this point, so types are reliable)
	{
		json_t *subsys = json_array();
		for (int s = 0; s < sip.n_subsystems; s++) {
			const auto &ss = sip.subsystems[s];
			json_t *ss_obj = json_object();

			json_object_set_new(ss_obj, "name", json_safe_string(ss.subobj_name));
			if (ss.type != SUBSYSTEM_NONE)
				json_object_set_new(ss_obj, "subsystem_type", json_string(subsystem_type_str(ss.type)));
			json_object_set_new(ss_obj, "max_hitpoints", json_real(ss.max_subsys_strength));

			// ss.pnt for a submodel-linked subsystem is the submodel's offset
			// relative to its parent, not the model frame; accumulate up the
			// chain.  Special-point subsystems (subobj_num < 0) store a
			// model-frame point already.
			vec3d ss_pos = ss.pnt;
			if (ss.subobj_num >= 0)
				model_find_submodel_offset(&ss_pos, pm, ss.subobj_num);
			json_object_set_new(ss_obj, "position", build_vec3d_json(ss_pos));
			json_object_set_new(ss_obj, "radius", json_real(ss.radius));

			if (ss.path_num >= 0 && ss.path_num < pm->n_paths)
				json_object_set_new(ss_obj, "path_name", json_safe_string(pm->paths[ss.path_num].name));

			// Turret-specific info
			bool has_turret_data = (ss.type == SUBSYSTEM_TURRET) ||
				(ss.primary_banks[0] >= 0) || (ss.secondary_banks[0] >= 0) ||
				(ss.turret_turning_rate > 0.0f);

			if (has_turret_data) {
				// Turret firing points are stored relative to the turret's gun
				// submodel (see model.h turret_firing_point), so accumulate
				// through that chain.  turret_norm is a direction, which offset
				// accumulation does not affect.
				json_object_set_new(ss_obj, "turret_firing_points",
					build_firing_points(ss.turret_firing_point, nullptr,
						&ss.turret_norm, ss.turret_num_firing_points, ss.turret_gun_sobj));

				if (ss.turret_turning_rate > 0.0f)
					json_object_set_new(ss_obj, "turret_turning_rate", json_real(ss.turret_turning_rate));

				// Convert FOV from dot-product to degrees for readability
				if (ss.turret_fov > -1.0f && ss.turret_fov < 1.0f) {
					float fov_deg = acosf(ss.turret_fov) * (180.0f / PI) * 2.0f;	// doubled since turret_fov is the half-angle
					json_object_set_new(ss_obj, "turret_fov_degrees", json_real(fov_deg));
				}

				// Turret primary weapons
				json_t *t_pri = json_array();
				for (int b = 0; b < MAX_SHIP_PRIMARY_BANKS; b++) {
					if (ss.primary_banks[b] >= 0 && ss.primary_banks[b] < weapon_info_size())
						json_array_append_new(t_pri, json_safe_string(Weapon_info[ss.primary_banks[b]].name));
				}
				json_object_set_new(ss_obj, "primary_weapons", t_pri);

				// Turret secondary weapons
				json_t *t_sec = json_array();
				for (int b = 0; b < MAX_SHIP_SECONDARY_BANKS; b++) {
					if (ss.secondary_banks[b] >= 0 && ss.secondary_banks[b] < weapon_info_size())
						json_array_append_new(t_sec, json_safe_string(Weapon_info[ss.secondary_banks[b]].name));
				}
				json_object_set_new(ss_obj, "secondary_weapons", t_sec);
			}

			// AWACS info
			if (ss.awacs_intensity > 0.0f) {
				json_object_set_new(ss_obj, "awacs_intensity", json_real(ss.awacs_intensity));
				json_object_set_new(ss_obj, "awacs_radius", json_real(ss.awacs_radius));
			}

			json_array_append_new(subsys, ss_obj);
		}
		json_object_set_new(obj, "subsystems", subsys);
	}

	return obj;
}

// Main-thread handler: load the model if needed, build the details JSON,
// cache it, and unload the model again.
static void main_thread_get_model_details(json_t *input, McpToolRequest *req)
{
	McpErrorSink sink(req);
	auto name = get_required_string(input, "ship_class", sink, true);
	if (!name) return;

	int sip_idx = ship_info_lookup(name);
	if (sip_idx < 0) {
		set_not_found_error(sink, "Ship class", name);
		return;
	}

	auto &sip = Ship_info[sip_idx];
	const char *canonical_name = sip.name;

	// Re-check the cache -- another request may have populated it while this
	// one was queued.
	{
		std::lock_guard<std::mutex> lock(model_cache_mutex);
		auto it = model_details_cache.find(canonical_name);
		if (it != model_details_cache.end()) {
			req->result_json = json_deep_copy(it->second);
			req->success = true;
			return;
		}
	}

	bool we_loaded_model;
	polymodel *pm = main_thread_acquire_model(sip, we_loaded_model, sink);
	if (!pm) return;

	json_t *result = make_json_tool_result(build_model_details_json(sip_idx, pm));

	{
		std::lock_guard<std::mutex> lock(model_cache_mutex);
		model_details_cache.emplace(SCP_string(canonical_name), json_incref(result));
	}

	// Unload the model if we were the ones who loaded it (model_unload also
	// resets sip.model_num to -1)
	if (we_loaded_model)
		model_unload(pm->id);

	req->result_json = result;
	req->success = true;
}

// Worker-side handler: probe the cache, otherwise marshal to the main thread.
// Reading polymodel data here would race with model_free_all() on the main
// thread during mission load.
static json_t *handle_get_ship_class_model_details(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto name = get_required_string(arguments, "ship_class", sink, true);
	if (!name) return err;

	int sip_idx = ship_info_lookup(name);
	if (sip_idx < 0)
		return make_not_found_error("Ship class", name);

	// Check cache (use canonical name from Ship_info for consistent keys).
	// Deep-copy the hit: jansson refcounts are not atomic, so a shared cache
	// tree must not be incref'd from a worker thread.
	const char *canonical_name = Ship_info[sip_idx].name;
	{
		std::lock_guard<std::mutex> lock(model_cache_mutex);
		auto it = model_details_cache.find(canonical_name);
		if (it != model_details_cache.end())
			return json_deep_copy(it->second);
	}

	return mcp_execute_on_main_thread(McpToolId::REFERENCE_TOOL, "get_ship_class_model_details", arguments);
}

// ---------------------------------------------------------------------------
// Dockpoint listing -- mirrors the docking_bays subset of
// get_ship_class_model_details (name, dock_types, position, normal); spline
// path names stay over there so callers picking a dockpoint for dock_ships
// don't need a second tool call.
// ---------------------------------------------------------------------------

// Main-thread handler: load the model if needed, build the dockpoint JSON,
// cache it, and unload the model again.
static void main_thread_list_dockpoints(json_t *input, McpToolRequest *req)
{
	McpErrorSink sink(req);
	auto name = get_required_string(input, "ship_class", sink, true);
	if (!name) return;

	int sip_idx = ship_info_lookup(name);
	if (sip_idx < 0) {
		set_not_found_error(sink, "Ship class", name);
		return;
	}

	auto &sip = Ship_info[sip_idx];
	const char *canonical_name = sip.name;

	// Re-check the cache -- another request may have populated it while this
	// one was queued.
	{
		std::lock_guard<std::mutex> lock(model_cache_mutex);
		auto it = dockpoints_cache.find(canonical_name);
		if (it != dockpoints_cache.end()) {
			req->result_json = json_deep_copy(it->second);
			req->success = true;
			return;
		}
	}

	bool we_loaded_model;
	polymodel *pm = main_thread_acquire_model(sip, we_loaded_model, sink);
	if (!pm) return;

	json_t *arr = json_array();
	for (int d = 0; d < pm->n_docks; d++)
		json_array_append_new(arr, build_dock_entry_json(pm, d, false));

	json_t *result = make_json_tool_result(arr);

	{
		std::lock_guard<std::mutex> lock(model_cache_mutex);
		dockpoints_cache.emplace(SCP_string(canonical_name), json_incref(result));
	}

	if (we_loaded_model)
		model_unload(pm->id);

	req->result_json = result;
	req->success = true;
}

// Worker-side handler: probe the cache, otherwise marshal to the main thread.
static json_t *handle_list_ship_class_dockpoints(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto name = get_required_string(arguments, "ship_class", sink, true);
	if (!name) return err;

	int sip_idx = ship_info_lookup(name);
	if (sip_idx < 0)
		return make_not_found_error("Ship class", name);

	// Deep-copy the hit: jansson refcounts are not atomic (see thread safety
	// note at the top of this file).
	const char *canonical_name = Ship_info[sip_idx].name;
	{
		std::lock_guard<std::mutex> lock(model_cache_mutex);
		auto it = dockpoints_cache.find(canonical_name);
		if (it != dockpoints_cache.end())
			return json_deep_copy(it->second);
	}

	return mcp_execute_on_main_thread(McpToolId::REFERENCE_TOOL, "list_ship_class_dockpoints", arguments);
}

// ---------------------------------------------------------------------------
// Subsystem name comparison
// ---------------------------------------------------------------------------

static json_t *handle_subsystem_names_compare(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto name1 = get_required_string(arguments, "name1", sink, false);
	if (!name1) return err;
	auto name2 = get_required_string(arguments, "name2", sink, false);
	if (!name2) return err;

	int cmp = subsystem_stricmp(name1, name2);

	json_t *result = make_tool_result(false, "Comparison result: %d (%s)", cmp, cmp == 0 ? "equal" : "not equal");

	json_t *sc = json_object();
	json_object_set_new(sc, "result", json_integer(cmp));
	json_object_set_new(result, "structuredContent", sc);

	return result;
}

static json_t *handle_subsystem_names_equal(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto name1 = get_required_string(arguments, "name1", sink, false);
	if (!name1) return err;
	auto name2 = get_required_string(arguments, "name2", sink, false);
	if (!name2) return err;

	bool equal = subsystem_stricmp(name1, name2) == 0;

	json_t *result = make_tool_result(equal
		? "The subsystem names are equal."
		: "The subsystem names are not equal.");

	json_t *sc = json_object();
	json_object_set_new(sc, "equal", json_boolean(equal));
	json_object_set_new(result, "structuredContent", sc);

	return result;
}

// ---------------------------------------------------------------------------
// Coordinate transformation
// ---------------------------------------------------------------------------

static json_t *handle_coordinate_transform(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);

	// Required: mode
	auto mode_str = get_required_string(arguments, "mode", sink, true);
	if (!mode_str) return err;
	static const SCP_vector<const char*> mode_values = { "local_to_world", "world_to_local" };
	if (!check_string_enum(mode_str, mode_values, "mode", sink)) return err;
	bool local_to_world = (strcmp(mode_str, "local_to_world") == 0);

	// Required: reference_frame_orientation
	auto ref_orient_opt = get_required_matrix(arguments, "reference_frame_orientation", sink);
	if (!ref_orient_opt.has_value()) return err;
	matrix ref_orient = *ref_orient_opt;

	// Optional: reference_frame_position (defaults to origin)
	vec3d ref_position = get_optional_vec3d(arguments, "reference_frame_position", sink)
		.value_or(vmd_zero_vector);
	if (err) return err;

	// Optional inputs (at least one required)
	auto position = get_optional_vec3d(arguments, "position", sink);
	auto normal = get_optional_vec3d(arguments, "normal", sink);
	auto orientation = get_optional_matrix(arguments, "orientation", sink);
	if (err) return err;

	if (!position && !normal && !orientation)
		return make_tool_result(
			"At least one of 'position', 'normal', or 'orientation' must be provided.", true);

	json_t *obj = json_object();

	if (position) {
		vec3d result;
		if (local_to_world) {
			vm_vec_unrotate(&result, &(*position), &ref_orient);
			vm_vec_add2(&result, &ref_position);
		} else {
			vm_vec_sub(&result, &(*position), &ref_position);
			vec3d temp = result;
			vm_vec_rotate(&result, &temp, &ref_orient);
		}
		json_object_set_new(obj, "position", build_vec3d_json(result));
	}

	if (normal) {
		vec3d result;
		if (local_to_world) {
			vm_vec_unrotate(&result, &(*normal), &ref_orient);
		} else {
			vm_vec_rotate(&result, &(*normal), &ref_orient);
		}
		json_object_set_new(obj, "normal", build_vec3d_json(result));
	}

	if (orientation) {
		matrix result;
		if (local_to_world) {
			vm_matrix_x_matrix(&result, &ref_orient, &(*orientation));
		} else {
			matrix ref_orient_t;
			vm_copy_transpose(&ref_orient_t, &ref_orient);
			vm_matrix_x_matrix(&result, &ref_orient_t, &(*orientation));
		}
		json_object_set_new(obj, "orientation", build_matrix_json(result));
	}

	return make_json_tool_result(obj);
}

// ---------------------------------------------------------------------------
// Persona and talking head reference tools
// ---------------------------------------------------------------------------

static json_t *handle_list_personas(json_t * /*arguments*/)
{
	json_t *arr = json_array();

	for (const auto &p : Personas) {
		json_t *entry = json_object();
		json_object_set_new(entry, "name", json_safe_string(p.name));

		// Derive persona_type from type flag bits
		const char *persona_type = "unknown";
		for (int j = 0; j < MAX_PERSONA_TYPES; j++) {
			if (p.flags & (1 << j)) {
				persona_type = Persona_type_names[j];
				break;
			}
		}
		json_object_set_new(entry, "persona_type", json_string(persona_type));

		// Decode species_bitfield into species name array
		json_t *species_arr = json_array();
		for (int j = 0; j < (int)Species_info.size() && j < 32; j++) {
			if (p.species_bitfield & (1 << j))
				json_array_append_new(species_arr, json_safe_string(Species_info[j].species_name));
		}
		json_object_set_new(entry, "species", species_arr);

		json_array_append_new(arr, entry);
	}

	return make_json_tool_result(arr);
}

// Snapshotted by mcp_reference_tools_init() on the main thread; immutable
// afterwards.  The head list only depends on startup-static data, but it is
// read out of the Messages vector, which REALLOCATES when mission messages
// are added on the main thread -- so workers must not walk Messages directly.
static SCP_vector<SCP_string> talking_heads_snapshot;

// Collect unique head names, matching event_editor::OnInitDialog() logic.
// Main thread only, called once from mcp_reference_tools_init().
static void snapshot_talking_heads()
{
	auto &heads = talking_heads_snapshot;
	auto maybe_add = [&](const char *name) {
		if (!SCP_vector_contains_lcase(heads, name))
			heads.push_back(name);
	};

	// Heads referenced by existing builtin messages
	for (int i = 0; i < Num_builtin_messages; i++) {
		if (Messages[i].avi_info.name)
			maybe_add(Messages[i].avi_info.name);
	}

	// Hardcoded heads (unless disabled by mod table)
	if (!Disable_hc_message_ani) {
		static const char *hardcoded_heads[] = {
			"Head-TP2", "Head-VC2", "Head-TP4", "Head-TP5", "Head-TP6",
			"Head-TP7", "Head-TP8", "Head-VP2", "Head-CM2", "Head-CM3",
			"Head-CM4", "Head-CM5", "Head-BSH"
		};
		for (const char *h : hardcoded_heads)
			maybe_add(h);
	}

	// Custom heads from mod table
	for (const auto &h : Custom_head_anis) {
		maybe_add(h.c_str());
	}
}

static json_t *handle_list_talking_heads(json_t * /*arguments*/)
{
	json_t *arr = json_array();
	for (const auto &h : talking_heads_snapshot)
		json_array_append_new(arr, json_safe_string(h.c_str()));

	return make_json_tool_result(arr);
}

// ---------------------------------------------------------------------------
// Fonts
// ---------------------------------------------------------------------------

static json_t *handle_list_fonts(json_t * /*arguments*/)
{
	int n = font::FontManager::numberOfFonts();
	json_t *arr = json_array();

	for (int i = 0; i < n; i++) {
		font::FSFont *f = font::FontManager::getFont(i);
		if (!f)
			continue;

		json_t *item = json_object();
		json_object_set_new(item, "name", json_safe_string(f->getName().c_str()));
		json_object_set_new(item, "filename", json_safe_string(f->getFilename().c_str()));

		const char *type_str;
		switch (f->getType()) {
			case font::VFNT_FONT:    type_str = "volition_font"; break;
			case font::NVG_FONT:     type_str = "truetype";      break;
			default:                 type_str = "unknown";       break;
		}
		json_object_set_new(item, "type", json_string(type_str));

		json_array_append_new(arr, item);
	}

	return make_json_tool_result(arr);
}

static json_t *handle_list_ai_classes(json_t * /*arguments*/)
{
	json_t *arr = json_array();
	for (int i = 0; i < Num_ai_classes; i++) {
		json_t *item = json_object();
		json_object_set_new(item, "name", json_safe_string(Ai_classes[i].name));
		json_array_append_new(arr, item);
	}
	return make_json_tool_result(arr);
}

// Enumerates the engine's SUBSYSTEM_* values (skipping NONE/MAX sentinels).
// Same mapping subsystem_type_str uses for the subsystem_type field in
// get_ship_class_model_details.subsystems[].
static json_t *handle_list_subsystem_types(json_t * /*arguments*/)
{
	json_t *arr = json_array();
	for (int t = SUBSYSTEM_ENGINE; t <= SUBSYSTEM_UNKNOWN; t++) {
		json_t *item = json_object();
		json_object_set_new(item, "name", json_safe_string(subsystem_type_str(t)));
		json_array_append_new(arr, item);
	}
	return make_json_tool_result(arr);
}

static json_t *handle_list_defined_ai_goals(json_t * /*arguments*/)
{
	json_t *arr = json_array();
	for (int i = 0; i < Num_ai_goals; i++) {
		json_t *entry = json_object();
		json_object_set_new(entry, "name", json_safe_string(Ai_goal_names[i].name));
		json_array_append_new(arr, entry);
	}
	return make_json_tool_result(arr);
}

static json_t *handle_list_defined_player_orders(json_t * /*arguments*/)
{
	json_t *arr = json_array();
	for (const auto &o : Player_orders) {
		// Skip the NO_ORDER_ITEM sentinel — it exists only to keep the legacy
		// #define indices aligned with the array, not as a real order.
		// legacy_id is private on player_order, so match on parse_name.
		if (o.parse_name == "no order")
			continue;
		json_t *entry = json_object();
		json_object_set_new(entry, "parse_name", json_safe_string(o.parse_name.c_str()));
		json_object_set_new(entry, "hud_name",   json_safe_string(o.hud_name.c_str()));
		json_array_append_new(arr, entry);
	}
	return make_json_tool_result(arr);
}

extern void get_wing_delta(vec3d *delta, int wing_index);

static json_t *handle_list_wing_formations(json_t * /*arguments*/)
{
	auto build_entry = [](const char *name, const vec3d *positions, size_t n) {
		json_t *item = json_object();
		json_object_set_new(item, "name", json_safe_string(name));
		json_t *arr = json_array();
		for (size_t i = 0; i < n; i++)
			json_array_append_new(arr, build_vec3d_json(positions[i]));
		json_object_set_new(item, "positions", arr);
		return item;
	};

	json_t *arr = json_array();

	// Engine's built-in retail formation
	std::array<vec3d, MAX_SHIPS_PER_WING - 1> default_positions;
	for (int i = 0; i < MAX_SHIPS_PER_WING - 1; i++)
		get_wing_delta(&default_positions[i], i + 1);  // wing_index 0 is the leader
	json_array_append_new(arr, build_entry("default", default_positions.data(), default_positions.size()));

	// Modder-defined formations
	for (const auto &f : Wing_formations)
		json_array_append_new(arr, build_entry(f.name, f.positions.data(), f.positions.size()));

	return make_json_tool_result(arr);
}

static json_t *handle_list_ai_profiles(json_t * /*arguments*/)
{
	json_t *arr = json_array();
	for (int i = 0; i < sz2i(Ai_profiles.size()); i++) {
		json_t *item = json_object();
		json_object_set_new(item, "name", json_safe_string(Ai_profiles[i].profile_name));
		if (i == Default_ai_profile)
			json_object_set_new(item, "is_default", json_true());
		json_array_append_new(arr, item);
	}
	return make_json_tool_result(arr);
}

// Shared handler for name-list tools.  GetName extracts a const char* from
// each element; it handles both char[] members (which decay) and SCP_string
// members (via .c_str()) transparently.
template <typename Container, typename GetName>
static json_t *handle_list_names(const Container &items, GetName get_name)
{
	json_t *arr = json_array();
	for (const auto &item : items) {
		json_array_append_new(arr, json_safe_string(get_name(item)));
	}
	return make_json_tool_result(arr);
}

// Similar to the above, but for arrays.
template <typename Container, typename GetName>
static json_t *handle_list_names(const Container &items, const size_t num, GetName get_name)
{
	json_t *arr = json_array();
	for (size_t i = 0; i < num; ++i) {
		json_array_append_new(arr, json_safe_string(get_name(items[i])));
	}
	return make_json_tool_result(arr);
}

static json_t *handle_list_persona_types(json_t * /*arguments*/)
{
	return handle_list_names(Persona_type_names, MAX_PERSONA_TYPES, [](const char *name) { return name; });
}

static json_t *handle_list_icon_types(json_t * /*arguments*/)
{
	// Icon_names is declared without a bound in missionparse.h, so use the
	// sized-array overload.
	return handle_list_names(Icon_names, MIN_BRIEF_ICONS, [](const char *name) { return name; });
}

// Shared handler for flag-listing tools.  The flags[] and descs[] arrays are
// parallel — same length, same order, same enum values.
template <typename FlagEnum>
static json_t *handle_list_flags(const flag_def_list_new<FlagEnum> *flags,
	const parse_object_flag_description<FlagEnum> *descs, size_t count)
{
	json_t *arr = json_array();
	for (size_t i = 0; i < count; i++) {
		if (!flags[i].in_use)
			continue;

		json_t *item = json_object();
		json_object_set_new(item, "name", json_string(flags[i].name));
		json_object_set_new(item, "description", json_string(descs[i].flag_desc));
		json_array_append_new(arr, item);
	}
	return make_json_tool_result(arr);
}

// MCP-visible subset of Parse_object_flags.  Filters out flags that the MCP
// surface excludes (see mcp_ship_flag_excluded in mcp_ships.h), keeping the flag and
// description arrays parallel so handle_list_flags can index both with the
// same i.
struct mcp_visible_ship_flags
{
	SCP_vector<flag_def_list_new<Mission::Parse_Object_Flags>>             flags;
	SCP_vector<parse_object_flag_description<Mission::Parse_Object_Flags>> descs;
};

static const mcp_visible_ship_flags &get_mcp_visible_ship_flags()
{
	static const mcp_visible_ship_flags cache = []() {
		mcp_visible_ship_flags out;
		out.flags.reserve(Num_parse_object_flags);
		out.descs.reserve(Num_parse_object_flags);
		for (size_t i = 0; i < Num_parse_object_flags; i++) {
			if (mcp_ship_flag_excluded(Parse_object_flags[i].def))
				continue;
			out.flags.push_back(Parse_object_flags[i]);
			out.descs.push_back(Parse_object_flag_descriptions[i]);
		}
		return out;
	}();
	return cache;
}

// MCP-visible subset of Parse_wing_flags.  Same rationale as mcp_visible_ship_flags.
struct mcp_visible_wing_flags
{
	SCP_vector<flag_def_list_new<Ship::Wing_Flags>>             flags;
	SCP_vector<parse_object_flag_description<Ship::Wing_Flags>> descs;
};

static const mcp_visible_wing_flags &get_mcp_visible_wing_flags()
{
	static const mcp_visible_wing_flags cache = []() {
		mcp_visible_wing_flags out;
		out.flags.reserve(Num_parse_wing_flags);
		out.descs.reserve(Num_parse_wing_flags);
		for (size_t i = 0; i < Num_parse_wing_flags; i++) {
			if (mcp_wing_flag_excluded(Parse_wing_flags[i].def))
				continue;
			out.flags.push_back(Parse_wing_flags[i]);
			out.descs.push_back(Parse_wing_flag_descriptions[i]);
		}
		return out;
	}();
	return cache;
}

// ---------------------------------------------------------------------------
// Scripting API documentation
// ---------------------------------------------------------------------------
// The scripting API cache stores the raw json_t* tree from build_json_doc().
// All scripting query tools share this cache, each extracting what they need.
// The cache is built lazily on first access and never modified thereafter.
// ---------------------------------------------------------------------------

static json_t *get_scripting_api_doc()
{
	// Hold the lock across the entire generation + cache write to prevent
	// two threads from calling OutputDocumentation concurrently.
	// Doc generation is a one-time cost; the second thread simply blocks.
	std::lock_guard<std::mutex> lock(scripting_api_cache_mutex);
	if (scripting_api_cache)
		return scripting_api_cache;

	const auto doc = Script_system.OutputDocumentation([](const SCP_string& error) {
		mprintf(("MCP scripting API: documentation error: %s\n", error.c_str()));
	});

	scripting_api_cache = scripting::build_json_doc(doc);
	return scripting_api_cache;
}

#define GET_SCRIPTING_DOC_OR_RETURN(var) \
	json_t *var = get_scripting_api_doc(); \
	if (!var) return make_tool_result("Failed to generate scripting API documentation.", true)

static json_t *handle_list_scripting_elements(json_t *arguments)
{
	GET_SCRIPTING_DOC_OR_RETURN(doc);

	json_t *err = nullptr;
	McpErrorSink sink(&err);

	auto filter_type = get_optional_string(arguments, "element_type", sink);
	auto filter_search = get_optional_string(arguments, "search", sink);
	if (err) return err;

	json_t *elements = json_object_get(doc, "elements");

	// Phase 1: collect candidates that pass type filter, build index of filtered elements
	SCP_vector<size_t> filtered;
	size_t idx;
	json_t *el;
	json_array_foreach(elements, idx, el) {
		const char *el_type = json_string_value(json_object_get(el, "type"));
		if (filter_type && el_type && stricmp(filter_type, el_type) != 0)
			continue;
		filtered.push_back(idx);
	}

	// Phase 2: fuzzy search across both name and shortName fields (best cost wins)
	size_t max_name_length = std::max(
		json_array_max_string_length(elements, "name"),
		json_array_max_string_length(elements, "shortName"));

	SCP_string search_str(filter_search ? filter_search : "");
	auto matches = fuzzy_search_and_sort(filtered.size(), filter_search,
		[&](size_t fi) -> size_t {
			json_t *e = json_array_get(elements, filtered[fi]);
			const char *name = json_string_value(json_object_get(e, "name"));
			const char *shortName = json_string_value(json_object_get(e, "shortName"));

			size_t best_cost = SCP_string::npos;
			if (name) {
				size_t c = fuzzy_match_cost(name, search_str, max_name_length);
				if (c != SCP_string::npos && c < best_cost)
					best_cost = c;
			}
			if (shortName && shortName[0]) {
				size_t c = fuzzy_match_cost(shortName, search_str, max_name_length);
				if (c != SCP_string::npos && c < best_cost)
					best_cost = c;
			}
			return best_cost;
		});

	// Build result array
	json_t *arr = json_array();
	for (const auto &match : matches) {
		json_t *e = json_array_get(elements, filtered[match.first]);
		const char *name = json_string_value(json_object_get(e, "name"));
		const char *shortName = json_string_value(json_object_get(e, "shortName"));
		const char *el_type = json_string_value(json_object_get(e, "type"));
		const char *desc = json_string_value(json_object_get(e, "description"));

		json_t *item = json_object();
		json_object_set_new(item, "name", json_string(name ? name : ""));
		if (shortName && shortName[0])
			json_object_set_new(item, "shortName", json_string(shortName));
		json_object_set_new(item, "element_type", json_string(el_type ? el_type : ""));
		if (desc && desc[0])
			json_object_set_new(item, "description", json_string(desc));

		json_t *superClass = json_object_get(e, "superClass");
		if (superClass && json_is_string(superClass) && json_string_value(superClass)[0])
			json_object_set_new(item, "superClass", json_string(json_string_value(superClass)));

		json_t *children = json_object_get(e, "children");
		json_object_set_new(item, "child_count", json_integer(children ? (json_int_t)json_array_size(children) : 0));

		json_array_append_new(arr, item);
	}

	return make_json_tool_result(arr);
}

static json_t *handle_get_scripting_element(json_t *arguments)
{
	GET_SCRIPTING_DOC_OR_RETURN(doc);

	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto name = get_required_string(arguments, "name", sink, true);
	if (!name)
		return err;

	json_t *elements = json_object_get(doc, "elements");
	size_t idx;
	json_t *el;
	json_array_foreach(elements, idx, el) {
		const char *el_name = json_string_value(json_object_get(el, "name"));
		const char *el_short = json_string_value(json_object_get(el, "shortName"));

		// json_deep_copy, not json_incref: the doc tree is shared across
		// worker threads and jansson refcounts are not atomic
		if ((el_name && !stricmp(name, el_name)) || (el_short && el_short[0] && !stricmp(name, el_short)))
			return make_json_tool_result(json_deep_copy(el));
	}

	return make_not_found_error("Scripting element", name);
}

static json_t *handle_search_scripting_children(json_t *arguments)
{
	GET_SCRIPTING_DOC_OR_RETURN(doc);

	json_t *err = nullptr;
	McpErrorSink sink(&err);

	auto filter_search = get_optional_string(arguments, "search", sink);
	auto filter_child_type = get_optional_string(arguments, "child_type", sink);
	if (err) return err;

	if ((!filter_search || !filter_search[0]) && (!filter_child_type || !filter_child_type[0]))
		return make_tool_result("At least one of 'search' or 'child_type' must be specified.", true);

	json_t *elements = json_object_get(doc, "elements");

	bool has_search = filter_search && filter_search[0];
	SCP_string search_str;
	size_t max_name_length = 0;

	if (has_search) {
		search_str = filter_search;
		// Compute max child name length for threshold calculation
		size_t el_idx;
		json_t *el;
		json_array_foreach(elements, el_idx, el) {
			json_t *children = json_object_get(el, "children");
			if (!children)
				continue;
			size_t ch_idx;
			json_t *ch;
			json_array_foreach(children, ch_idx, ch) {
				const char *n = json_string_value(json_object_get(ch, "name"));
				if (n) {
					size_t len = strlen(n);
					if (len > max_name_length)
						max_name_length = len;
				}
			}
		}
	}

	// Collect matching children (with fuzzy cost if searching)
	struct child_match { size_t el_idx; size_t ch_idx; size_t cost; };
	SCP_vector<child_match> matches;

	size_t el_idx;
	json_t *el;
	json_array_foreach(elements, el_idx, el) {
		json_t *children = json_object_get(el, "children");
		if (!children)
			continue;

		size_t ch_idx;
		json_t *ch;
		json_array_foreach(children, ch_idx, ch) {
			const char *ch_name = json_string_value(json_object_get(ch, "name"));
			const char *ch_type = json_string_value(json_object_get(ch, "type"));

			if (filter_child_type && ch_type && stricmp(filter_child_type, ch_type) != 0)
				continue;

			if (has_search) {
				if (!ch_name)
					continue;
				size_t cost = fuzzy_match_cost(ch_name, search_str, max_name_length);
				if (cost == SCP_string::npos)
					continue;
				matches.push_back({el_idx, ch_idx, cost});
			} else {
				matches.push_back({el_idx, ch_idx, 0});
			}
		}
	}

	// Sort by cost when searching (best match first)
	if (has_search) {
		std::stable_sort(matches.begin(), matches.end(), [](const child_match &a, const child_match &b) {
			return a.cost < b.cost;
		});
	}

	// Build result array
	json_t *arr = json_array();
	for (const auto &match : matches) {
		json_t *e = json_array_get(elements, match.el_idx);
		const char *parent_name = json_string_value(json_object_get(e, "name"));
		const char *parent_short = json_string_value(json_object_get(e, "shortName"));
		const char *parent_type = json_string_value(json_object_get(e, "type"));

		json_t *ch = json_array_get(json_object_get(e, "children"), match.ch_idx);
		const char *ch_name = json_string_value(json_object_get(ch, "name"));
		const char *ch_type = json_string_value(json_object_get(ch, "type"));
		const char *ch_desc = json_string_value(json_object_get(ch, "description"));

		json_t *item = json_object();
		json_object_set_new(item, "parent_name", json_string(parent_name ? parent_name : ""));
		if (parent_short && parent_short[0])
			json_object_set_new(item, "parent_shortName", json_string(parent_short));
		json_object_set_new(item, "parent_element_type", json_string(parent_type ? parent_type : ""));
		json_object_set_new(item, "name", json_string(ch_name ? ch_name : ""));
		json_object_set_new(item, "child_type", json_string(ch_type ? ch_type : ""));
		if (ch_desc && ch_desc[0])
			json_object_set_new(item, "description", json_string(ch_desc));

		json_array_append_new(arr, item);
	}

	return make_json_tool_result(arr);
}

static json_t *handle_list_scripting_hooks(json_t *arguments)
{
	GET_SCRIPTING_DOC_OR_RETURN(doc);

	json_t *err = nullptr;
	McpErrorSink sink(&err);

	auto filter_name = get_optional_string(arguments, "name", sink);
	auto filter_search = get_optional_string(arguments, "search", sink);
	auto filter_overridable = get_optional_bool(arguments, "overridable", sink);
	if (err) return err;

	json_t *actions = json_object_get(doc, "actions");

	// Detail mode: return full hook by exact name
	if (filter_name && filter_name[0]) {
		size_t idx;
		json_t *action;
		json_array_foreach(actions, idx, action) {
			const char *name = json_string_value(json_object_get(action, "name"));
			// json_deep_copy, not json_incref: shared doc tree, non-atomic refcounts
			if (name && stricmp(filter_name, name) == 0)
				return make_json_tool_result(json_deep_copy(action));
		}
		return make_not_found_error("Scripting hook", filter_name);
	}

	// Phase 1: collect candidates that pass overridable filter
	SCP_vector<std::pair<size_t, const char *>> candidates;
	size_t idx;
	json_t *action;
	json_array_foreach(actions, idx, action) {
		const char *name = json_string_value(json_object_get(action, "name"));
		bool overridable = json_is_true(json_object_get(action, "overridable"));

		if (filter_overridable.has_value() && overridable != *filter_overridable)
			continue;

		candidates.emplace_back(idx, name);
	}

	// Phase 2: fuzzy search and sort
	auto matches = fuzzy_search_and_sort(candidates, filter_search);

	// Build result array
	json_t *arr = json_array();
	for (const auto &match : matches) {
		json_t *a = json_array_get(actions, match.first);
		const char *name = json_string_value(json_object_get(a, "name"));
		const char *desc = json_string_value(json_object_get(a, "description"));
		bool overridable = json_is_true(json_object_get(a, "overridable"));

		json_t *item = json_object();
		json_object_set_new(item, "name", json_string(name ? name : ""));
		if (desc && desc[0])
			json_object_set_new(item, "description", json_string(desc));
		json_object_set_new(item, "overridable", json_boolean(overridable));

		json_t *hookVars = json_object_get(a, "hookVars");
		json_object_set_new(item, "hookVar_count", json_integer(hookVars ? (json_int_t)json_array_size(hookVars) : 0));

		json_t *conditions = json_object_get(a, "conditions");
		json_object_set_new(item, "condition_count", json_integer(conditions ? (json_int_t)json_array_size(conditions) : 0));

		json_array_append_new(arr, item);
	}

	return make_json_tool_result(arr);
}

static json_t *handle_list_scripting_enums(json_t *arguments)
{
	GET_SCRIPTING_DOC_OR_RETURN(doc);

	json_t *err = nullptr;
	McpErrorSink sink(&err);

	auto filter_search = get_optional_string(arguments, "search", sink);
	if (err) return err;

	json_t *enums = json_object_get(doc, "enums");
	bool has_search = filter_search && filter_search[0];

	if (has_search) {
		SCP_string search_str(filter_search);

		// Compute max key length for threshold calculation
		size_t max_key_length = 0;
		const char *key;
		json_t *value;
		json_object_foreach(enums, key, value) {
			if (key) {
				size_t len = strlen(key);
				if (len > max_key_length)
					max_key_length = len;
			}
		}

		// Collect matching enums with their costs
		SCP_vector<std::pair<const char *, size_t>> matches;  // (key, cost)
		json_object_foreach(enums, key, value) {
			if (!key)
				continue;
			size_t cost = fuzzy_match_cost(key, search_str, max_key_length);
			if (cost == SCP_string::npos)
				continue;
			matches.emplace_back(key, cost);
		}

		// Sort by cost (best match first)
		std::stable_sort(matches.begin(), matches.end(), [](const std::pair<const char *, size_t> &a, const std::pair<const char *, size_t> &b) {
			return a.second < b.second;
		});

		// Build result as ordered array of {name, value} to preserve sort order
		json_t *arr = json_array();
		for (const auto &match : matches) {
			json_t *item = json_object();
			json_object_set_new(item, "name", json_string(match.first));
			// json_deep_copy, not json_copy: a shallow copy would incref the
			// shared doc tree's members (non-atomic refcounts)
			json_object_set_new(item, "value", json_deep_copy(json_object_get(enums, match.first)));
			json_array_append_new(arr, item);
		}
		return make_json_tool_result(arr);
	}

	// No search: return as object (original format)
	json_t *result = json_object();
	const char *key;
	json_t *value;
	json_object_foreach(enums, key, value) {
		// json_deep_copy, not json_incref: shared doc tree, non-atomic refcounts
		json_object_set_new(result, key, json_deep_copy(value));
	}

	return make_json_tool_result(result);
}

static json_t *handle_get_scripting_misc(json_t *arguments)
{
	GET_SCRIPTING_DOC_OR_RETURN(doc);

	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto section = get_required_string(arguments, "section", sink, true);
	if (!section)
		return err;

	json_t *data = json_object_get(doc, section);
	if (!data)
		return make_tool_result(true, "Unknown section '%s'. Valid values: conditions, options, globalVars.", section);

	// json_deep_copy, not json_incref: shared doc tree, non-atomic refcounts
	return make_json_tool_result(json_deep_copy(data));
}

// ---------------------------------------------------------------------------
// Mission file listing
//
// cf_* functions read cfile global state that the main thread also uses
// freely (mission save/load, model/texture loads), so these tools marshal to
// the main thread rather than racing with it.  The listing must stay live
// (missions are saved while the server runs), so it cannot be snapshotted
// at init like the other cfile reads.
// ---------------------------------------------------------------------------

// Names a root the way get_root_paths does, from its location flags.  Labels are not
// unique: a directory and the packfiles beneath it all carry the same flags.
static const char *mcp_root_label(uint32_t location_flags)
{
	bool user = (location_flags & CF_LOCATION_ROOT_USER) != 0;

	if (location_flags & CF_LOCATION_TYPE_PRIMARY_MOD)
		return user ? "user_primary_mod" : "game_primary_mod";
	if (location_flags & CF_LOCATION_TYPE_SECONDARY_MODS)
		return user ? "user_secondary_mod" : "game_secondary_mod";
	if (location_flags & CF_LOCATION_ROOT_MEMORY)
		return "memory";

	return user ? "user_root" : "game_root";
}

// Main thread only.
static json_t *main_thread_build_list_missions()
{
	auto roots = cf_get_file_list_by_root(CF_TYPE_MISSIONS, "*.fs2");

	json_t *arr = json_array();

	for (auto &root : roots) {
		json_t *missions = json_array();

		for (auto &file : root.files) {
			json_t *entry = json_object();
			json_object_set_new(entry, "filename", json_safe_string(file.name_ext.c_str()));

			// Format write_time as ISO 8601
			char timebuf[32];
			struct tm tm_buf;
			bool time_ok;
#ifdef _WIN32
			time_ok = (localtime_s(&tm_buf, &file.write_time) == 0);
#else
			time_ok = (localtime_r(&file.write_time, &tm_buf) != nullptr);
#endif
			if (time_ok) {
				strftime(timebuf, sizeof(timebuf), "%Y-%m-%dT%H:%M:%S", &tm_buf);
				json_object_set_new(entry, "modified", json_string(timebuf));
			}

			json_array_append_new(missions, entry);
		}

		json_t *obj = json_object();
		json_object_set_new(obj, "label", json_string(mcp_root_label(root.location_flags)));
		json_object_set_new(obj, "path", json_safe_string(root.path.c_str()));
		json_object_set_new(obj, "packed", json_boolean(root.packfile));
		json_object_set_new(obj, "missions", missions);

		json_array_append_new(arr, obj);
	}

	return make_json_tool_result(arr);
}

// Worker-side handler: marshal to the main thread (cfile access).
static json_t *handle_list_missions(json_t * /*arguments*/)
{
	return mcp_execute_on_main_thread(McpToolId::REFERENCE_TOOL, "list_missions");
}

// Main thread only.
static json_t *main_thread_build_root_paths()
{
	// Packfiles are roots too, but they aren't directories, so leave them out.  The
	// in-memory root has no path at all.
	json_t *arr = json_array();

	for (auto &root : cf_get_roots()) {
		if (root.packfile || root.path.empty())
			continue;

		json_t *entry = json_object();
		json_object_set_new(entry, "label", json_string(mcp_root_label(root.location_flags)));
		json_object_set_new(entry, "path", json_safe_string(root.path.c_str()));
		json_array_append_new(arr, entry);
	}

	return make_json_tool_result(arr);
}

// Worker-side handler: marshal to the main thread (cfile access).
static json_t *handle_get_root_paths(json_t * /*arguments*/)
{
	return mcp_execute_on_main_thread(McpToolId::REFERENCE_TOOL, "get_root_paths");
}

// ---------------------------------------------------------------------------
// Handlers defined after the helpers they depend on
// ---------------------------------------------------------------------------

static json_t *handle_list_sexp_argument_values(json_t *arguments)
{
	json_t *err = nullptr;
	McpErrorSink sink(&err);
	auto name = get_required_string(arguments, "name", sink, true);
	if (!name)
		return err;

	int opf = opf_from_name(name);
	if (opf < 0)
		return make_tool_result(
			"Unknown argument type. Call get_sexp_argument_type without arguments to list all types.", true);

	// Optional: node index for context-filtered results
	int parent_node = get_optional_integer(arguments, "node", sink).value_or(-1);
	auto arg_index_opt = get_optional_integer(arguments, "arg_index", sink);
	if (err) return err;
	int arg_index = -1;  // sentinel: no context filter
	if (arg_index_opt.has_value()) {
		if (*arg_index_opt < 1) {
			sink.set_error("arg_index must be positive (got %d); argument positions are 1-based",
				*arg_index_opt);
			return err;
		}
		arg_index = *arg_index_opt - 1;  // get_listing_opf expects 0-based
	}

	// Marshal the listing call to the main thread.  The get_listing_opf_*
	// helpers read main-thread-owned globals (Ships[], Wings[], etc.), so they
	// must not run on a mongoose worker thread.  The main-thread handler also
	// rebuilds the forest if dirty, eliminating the old retry loop.
	json_t *listing_args = json_object();
	json_object_set_new(listing_args, "opf", json_integer(opf));
	json_object_set_new(listing_args, "parent_node", json_integer(parent_node));
	json_object_set_new(listing_args, "arg_index", json_integer(arg_index));

	json_t *listing_result = mcp_execute_on_main_thread(McpToolId::GET_SEXP_LISTING, "get_sexp_listing", listing_args);
	json_decref(listing_args);

	// On success, listing_result is the raw JSON array of value strings.
	// On timeout/error, it's a tool-result object with "isError" — pass it through.
	if (!json_is_array(listing_result))
		return listing_result;

	json_t *obj = json_object();
	json_object_set_new(obj, "name", json_string(name));
	json_object_set_new(obj, "values", listing_result);
	return make_json_tool_result(obj);
}

static json_t *handle_list_sound_environment_presets(json_t * /*arguments*/)
{
	return handle_list_names(EFX_presets, [](const auto &e) { return e.name.c_str(); });
}

static json_t *handle_list_soundtracks(json_t * /*arguments*/)
{
	return handle_list_names(Soundtracks, [](const auto &e) -> const char* { return e.name; });
}

static json_t *handle_list_menu_music(json_t * /*arguments*/)
{
	return handle_list_names(Spooled_music, [](const auto &e) -> const char* { return e.name; });
}

static json_t *handle_list_mission_flags(json_t * /*arguments*/)
{
	return handle_list_flags(Parse_mission_flags, Parse_mission_flag_descriptions, Num_parse_mission_flags);
}

static json_t *handle_list_ship_flags(json_t * /*arguments*/)
{
	const auto &v = get_mcp_visible_ship_flags();
	return handle_list_flags(v.flags.data(), v.descs.data(), v.flags.size());
}

static json_t *handle_list_wing_flags(json_t * /*arguments*/)
{
	const auto &v = get_mcp_visible_wing_flags();
	return handle_list_flags(v.flags.data(), v.descs.data(), v.flags.size());
}

// ---------------------------------------------------------------------------
// Main-thread dispatch (REFERENCE_TOOL)
// ---------------------------------------------------------------------------

void mcp_handle_reference_tool_on_main_thread(const char *tool_name, json_t *input_json, McpToolRequest *req)
{
	if (strcmp(tool_name, "get_ship_class_model_details") == 0) {
		main_thread_get_model_details(input_json, req);
	} else if (strcmp(tool_name, "list_ship_class_dockpoints") == 0) {
		main_thread_list_dockpoints(input_json, req);
	} else if (strcmp(tool_name, "list_missions") == 0) {
		req->result_json = main_thread_build_list_missions();
		req->success = true;
	} else if (strcmp(tool_name, "get_root_paths") == 0) {
		req->result_json = main_thread_build_root_paths();
		req->success = true;
	} else {
		McpErrorSink sink(req);
		sink.set_error("Unknown main-thread reference tool: %s", tool_name);
	}
}

// ---------------------------------------------------------------------------
// Init / cleanup
// ---------------------------------------------------------------------------

void mcp_reference_tools_init()
{
	// Runs on the main thread before mg_start(), so no worker can observe
	// these caches mid-load.  Everything that would otherwise read cfile or
	// the Messages vector from a worker thread is loaded eagerly here.
	load_reference_notes();
	mod_info_content = load_config_file("MOD_INFO.md", false);
	snapshot_talking_heads();

	// Warm the scripting API cache on a background thread so the first
	// scripting tool call doesn't pay the full 30-60s generation cost.
	// get_scripting_api_doc() is mutex-protected, so concurrent tool calls
	// will simply block on the lock until the cache is ready.
	// NOTE: this assumes Script_system.OutputDocumentation only reads
	// scripting state that is static after startup (FRED does not run
	// scripts); if that ever changes, the warmup must move to the main thread.
	s_cache_warmup_thread = std::thread([]() {
		get_scripting_api_doc();
	});
}

void mcp_reference_tools_cleanup()
{
	// Wait for the cache warmup thread to finish before freeing caches.
	if (s_cache_warmup_thread.joinable())
		s_cache_warmup_thread.join();

	// Called after mg_stop() — no mongoose threads running, no lock needed.
	for (auto &pair : model_details_cache)
		json_decref(pair.second);
	model_details_cache.clear();

	for (auto &pair : dockpoints_cache)
		json_decref(pair.second);
	dockpoints_cache.clear();

	if (reference_notes_cache) {
		json_decref(reference_notes_cache);
		reference_notes_cache = nullptr;
	}

	if (scripting_api_cache) {
		json_decref(scripting_api_cache);
		scripting_api_cache = nullptr;
	}

	mod_info_content.clear();
	talking_heads_snapshot.clear();

	mcp_sexp_forest_cleanup();
}

// ---------------------------------------------------------------------------
// Tool table
// ---------------------------------------------------------------------------

const McpToolDef mcp_reference_tool_defs[] = {
	{ "list_ship_types", register_list_ship_types, handle_list_ship_types, nullptr, false },
	{ "get_ship_type", register_get_ship_type, handle_get_ship_type, nullptr, false },
	{ "list_ship_classes", register_list_ship_classes, handle_list_ship_classes, nullptr, false },
	{ "get_ship_class", register_get_ship_class, handle_get_ship_class, nullptr, false },
	{ "list_weapon_classes", register_list_weapon_classes, handle_list_weapon_classes, nullptr, false },
	{ "get_weapon_class", register_get_weapon_class, handle_get_weapon_class, nullptr, false },
	{ "list_species", register_list_species, handle_list_species, nullptr, false },
	{ "list_iffs", register_list_iffs, handle_list_iffs, nullptr, false },
	{ "get_iff", register_get_iff, handle_get_iff, nullptr, false },
	{ "list_intel_entries", register_list_intel_entries, handle_list_intel_entries, nullptr, false },
	{ "get_intel_entry", register_get_intel_entry, handle_get_intel_entry, nullptr, false },
	{ "list_sexp_categories", register_list_sexp_categories, handle_list_sexp_categories, nullptr, false },
	{ "list_sexp_operators", register_list_sexp_operators, handle_list_sexp_operators, nullptr, false },
	{ "get_sexp_operator", register_get_sexp_operator, handle_get_sexp_operator, nullptr, false },
	{ "get_mod_info", register_get_mod_info, handle_get_mod_info, nullptr, false },
	{ "list_reference_notes", register_list_reference_notes, handle_list_reference_notes, nullptr, false },
	{ "get_reference_note", register_get_reference_note, handle_get_reference_note, nullptr, false },
	{ "get_sexp_argument_type", register_get_sexp_argument_type, handle_get_sexp_argument_type, nullptr, false },
	{ "get_sexp_return_type", register_get_sexp_return_type, handle_get_sexp_return_type, nullptr, false },
	{ "list_sexp_argument_values", register_list_sexp_argument_values, handle_list_sexp_argument_values, nullptr, false },
	{ "get_ship_class_model_details", register_get_ship_class_model_details, handle_get_ship_class_model_details, nullptr, false },
	{ "list_ship_class_dockpoints", register_list_ship_class_dockpoints, handle_list_ship_class_dockpoints, nullptr, false },
	{ "subsystem_names_compare", register_subsystem_names_compare, handle_subsystem_names_compare, nullptr, false },
	{ "subsystem_names_equal", register_subsystem_names_equal, handle_subsystem_names_equal, nullptr, false },
	{ "coordinate_transform", register_coordinate_transform, handle_coordinate_transform, nullptr, false },
	{ "list_persona_types", register_list_persona_types, handle_list_persona_types, nullptr, false },
	{ "list_personas", register_list_personas, handle_list_personas, nullptr, false },
	{ "list_talking_heads", register_list_talking_heads, handle_list_talking_heads, nullptr, false },
	{ "list_missions", register_list_missions, handle_list_missions, nullptr, false },
	{ "list_fonts", register_list_fonts, handle_list_fonts, nullptr, false },
	{ "list_ai_classes", register_list_ai_classes, handle_list_ai_classes, nullptr, false },
	{ "list_subsystem_types", register_list_subsystem_types, handle_list_subsystem_types, nullptr, false },
	{ "list_defined_ai_goals", register_list_defined_ai_goals, handle_list_defined_ai_goals, nullptr, false },
	{ "list_defined_player_orders", register_list_defined_player_orders, handle_list_defined_player_orders, nullptr, false },
	{ "list_ai_profiles", register_list_ai_profiles, handle_list_ai_profiles, nullptr, false },
	{ "list_sound_environment_presets", register_list_sound_environment_presets, handle_list_sound_environment_presets, nullptr, false },
	{ "list_soundtracks", register_list_soundtracks, handle_list_soundtracks, nullptr, false },
	{ "list_menu_music", register_list_menu_music, handle_list_menu_music, nullptr, false },
	{ "list_icon_types", register_list_icon_types, handle_list_icon_types, nullptr, false },
	{ "list_mission_flags", register_list_mission_flags, handle_list_mission_flags, nullptr, false },
	{ "list_ship_flags", register_list_ship_flags, handle_list_ship_flags, nullptr, false },
	{ "list_wing_flags", register_list_wing_flags, handle_list_wing_flags, nullptr, false },
	{ "list_wing_formations", register_list_wing_formations, handle_list_wing_formations, nullptr, false },
	{ "list_scripting_elements", register_list_scripting_elements, handle_list_scripting_elements, nullptr, false },
	{ "get_scripting_element", register_get_scripting_element, handle_get_scripting_element, nullptr, false },
	{ "search_scripting_children", register_search_scripting_children, handle_search_scripting_children, nullptr, false },
	{ "list_scripting_hooks", register_list_scripting_hooks, handle_list_scripting_hooks, nullptr, false },
	{ "list_scripting_enums", register_list_scripting_enums, handle_list_scripting_enums, nullptr, false },
	{ "get_scripting_misc", register_get_scripting_misc, handle_get_scripting_misc, nullptr, false },
	{ "get_root_paths", register_get_root_paths, handle_get_root_paths, nullptr, false },
};
const size_t mcp_reference_tool_def_count = sizeof(mcp_reference_tool_defs) / sizeof(mcp_reference_tool_defs[0]);
