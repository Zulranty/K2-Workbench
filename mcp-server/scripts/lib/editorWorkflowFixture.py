import unreal


def setup(directory):
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    test = actors.spawn_actor_from_class(unreal.FunctionalTest, unreal.Vector())
    test.set_actor_label("K2 Fixture Functional Test")
    test.set_time_limit(1.0, unreal.FunctionalTestResult.SUCCEEDED)
    actors.spawn_actor_from_class(unreal.PlayerStart, unreal.Vector(0, 0, 200))
    unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).save_current_level()
    assets = unreal.AssetToolsHelpers.get_asset_tools()
    factory = unreal.WidgetBlueprintFactory()
    widget = assets.create_asset("WBP_Probe", directory, unreal.WidgetBlueprint, factory)
    assert widget, "Could not create fixture widget"
    unreal.EditorAssetLibrary.save_loaded_asset(widget, False)


def attach(directory):
    world, = unreal.EditorLevelLibrary.get_pie_worlds(False)
    widget_class = unreal.load_class(None, directory + "/WBP_Probe.WBP_Probe_C")
    library = unreal.get_default_object(unreal.load_class(None, "/Script/UMG.WidgetBlueprintLibrary"))
    player = unreal.GameplayStatics.get_player_controller(world, 0)
    widget = library.call_method("Create", args=(world, widget_class, player))
    assert widget, "Could not create fixture widget instance"
    widget.set_render_opacity(0.75)
    widget.add_to_viewport(10)
