# Creates the hotkey assets of Auto-Loot Portable Miners. Run in the FULL editor of the starter project,
# with this mod in <starter>\Mods\GameFeatures\AutoLootPortableMiners and ExampleMod present:
#   UnrealEditor.exe "<starter>\FactoryGame.uproject" -ExecutePythonScript="<this file>" -unattended -nosplash
# Makes:
#   /AutoLootPortableMiners/AutoLootPortableMiners          FGGameFeatureData (scans Input/ for child mapping contexts)
#   /AutoLootPortableMiners/Input/IA_ALPM_PickUpMiners      InputAction
#   /AutoLootPortableMiners/Input/IA_ALPM_DeployMiners      InputAction
#   /AutoLootPortableMiners/Input/MC_ALPM                   FGChildInputMappingContext, parent MC_PlayerActions
# Every line it prints starts with "ALPM assets:".
import unreal

EAL = unreal.EditorAssetLibrary
ROOT = "/AutoLootPortableMiners"
INPUT = ROOT + "/Input"
GFD = ROOT + "/AutoLootPortableMiners"
EXAMPLE_IA = "/ExampleMod/Inputs/Player/Actions/IA_TriggerExampleMessage_Play"
EXAMPLE_MC = "/ExampleMod/Inputs/Player/MC_ExampleMod_Play"
EXAMPLE_GFD = "/ExampleMod/ExampleMod"
DISPLAY = "Auto-Loot Portable Miners"

# name, setting name, display name, description, default key
ACTIONS = [
    ("IA_ALPM_PickUpMiners", "AutoLootPortableMiners_PickUp", "Pick up Portable Miners",
     "Picks up every Portable Miner within the hotkey range.", "RightBracket"),
    ("IA_ALPM_DeployMiners", "AutoLootPortableMiners_Deploy", "Deploy Portable Miners",
     "With Portable Miners in your hand, packs them onto the ore nodes within the hotkey range, closest node first.", "LeftBracket"),
]


def log(msg):
    unreal.log_warning("ALPM assets: " + msg)


def fail(msg):
    log("FAILED " + msg)
    raise RuntimeError("ALPM assets: " + msg)


reg = unreal.AssetRegistryHelpers.get_asset_registry()
reg.scan_paths_synchronous([ROOT, "/ExampleMod"], True)
for src in (EXAMPLE_IA, EXAMPLE_MC, EXAMPLE_GFD):
    if not EAL.does_asset_exist(src):
        fail("missing " + src + " (is ExampleMod in Mods\\GameFeatures?)")

for path in [INPUT + "/" + a[0] for a in ACTIONS] + [INPUT + "/MC_ALPM", GFD]:
    if EAL.does_asset_exist(path):
        EAL.delete_asset(path)

# --- Input actions ---
actions = []
for name, setting, display, desc, key in ACTIONS:
    ia = EAL.duplicate_asset(EXAMPLE_IA, INPUT + "/" + name)
    if ia is None:
        fail("could not create " + name)
    ia.set_editor_property("action_description", unreal.Text(desc))
    ia.set_editor_property("value_type", unreal.InputActionValueType.BOOLEAN)
    ia.set_editor_property("consume_input", False)
    ia.set_editor_property("triggers", [])
    ia.set_editor_property("modifiers", [])
    pmks = ia.get_editor_property("player_mappable_key_settings")
    if pmks is None:
        pmks = unreal.new_object(unreal.PlayerMappableKeySettings, outer=ia)
        ia.set_editor_property("player_mappable_key_settings", pmks)
    pmks.set_editor_property("name", setting)
    pmks.set_editor_property("display_name", unreal.Text(display))
    pmks.set_editor_property("display_category", unreal.Text(DISPLAY))
    EAL.save_loaded_asset(ia, False)
    actions.append((ia, key))
    log("{} setting={} display='{}'".format(name, pmks.get_editor_property("name"), pmks.get_editor_property("display_name")))

# --- Mapping context ---
example_mc = unreal.load_asset(EXAMPLE_MC)
log("ExampleMod parent context = {}".format(example_mc.get_editor_property("m_parent_context")))
parent = None
for data in reg.get_assets_by_class(unreal.TopLevelAssetPath("/Script/FactoryGame", "FGInputMappingContext"), True):
    if str(data.asset_name) == "MC_PlayerActions":
        parent = data.get_asset()
        break
if parent is None:
    fail("MC_PlayerActions not found")
log("parent context = " + parent.get_path_name())

mc = EAL.duplicate_asset(EXAMPLE_MC, INPUT + "/MC_ALPM")
if mc is None:
    fail("could not create MC_ALPM")
mappings = []
for ia, key_name in actions:
    m = unreal.EnhancedActionKeyMapping()
    m.set_editor_property("action", ia)
    k = unreal.Key()
    k.set_editor_property("key_name", key_name)
    m.set_editor_property("key", k)
    mappings.append(m)
mc.set_editor_property("mappings", mappings)
mc.set_editor_property("m_parent_context", parent)
mc.set_editor_property("m_display_name", unreal.Text(DISPLAY))
mc.set_editor_property("m_menu_priority", 250.0)
EAL.save_loaded_asset(mc, False)
log("MC_ALPM class={} mappings={} parent={}".format(
    mc.get_class().get_name(),
    [(str(m.get_editor_property("action").get_name()), str(m.get_editor_property("key").get_editor_property("key_name")))
     for m in mc.get_editor_property("mappings")],
    mc.get_editor_property("m_parent_context")))

# --- Game feature data ---
example_gfd = unreal.load_asset(EXAMPLE_GFD)
rules = example_gfd.get_editor_property("primary_asset_types_to_scan")
log("ExampleMod scan rules: " + ", ".join(str(r.get_editor_property("primary_asset_type")) for r in rules))
rule = None
for r in rules:
    if "ChildInputMappingContext" in str(r.get_editor_property("primary_asset_type")):
        rule = r
if rule is None:
    fail("ExampleMod has no FGChildInputMappingContext scan rule")
d = unreal.DirectoryPath()
d.set_editor_property("path", INPUT)
rule.set_editor_property("directories", [d])
rule.set_editor_property("specific_assets", [])

factory = unreal.DataAssetFactory()
factory.set_editor_property("data_asset_class", example_gfd.get_class())
gfd = unreal.AssetToolsHelpers.get_asset_tools().create_asset("AutoLootPortableMiners", ROOT, example_gfd.get_class(), factory)
if gfd is None:
    fail("could not create the game feature data")
gfd.set_editor_property("primary_asset_types_to_scan", [rule])
EAL.save_loaded_asset(gfd, False)
for r in gfd.get_editor_property("primary_asset_types_to_scan"):
    log("GFD class={} rule type={} dirs={}".format(gfd.get_class().get_name(), r.get_editor_property("primary_asset_type"),
        [x.get_editor_property("path") for x in r.get_editor_property("directories")]))
log("DONE")
