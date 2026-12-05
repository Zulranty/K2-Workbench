import ctypes
import json
import os
import time
from pathlib import Path

import unreal


class Point(ctypes.Structure):
    _fields_ = [("x", ctypes.c_long), ("y", ctypes.c_long)]


class Rect(ctypes.Structure):
    _fields_ = [(name, ctypes.c_long) for name in ("left", "top", "right", "bottom")]


class VirtualInputFixture:
    def __init__(self):
        world, = unreal.EditorLevelLibrary.get_pie_worlds(False)
        self.pc = unreal.GameplayStatics.get_player_controller(world, 0)
        self.viewport = unreal.get_engine_subsystem(unreal.GameViewportSubsystem)
        self.button = unreal.new_object(unreal.Button, outer=world, name="K2FixtureButton")
        self.button.set_visibility(unreal.SlateVisibility.VISIBLE)
        slot = unreal.GameViewportWidgetSlot()
        self.button.on_clicked.add_callable(self.clicked)
        assert self.viewport.add_widget(self.button, slot), "Could not add fixture to the game viewport"
        self.clicks = 0
        self.keyboard = unreal.Key()
        self.keyboard.set_editor_property("key_name", "Q")
        self.game_button = unreal.Key()
        self.game_button.set_editor_property("key_name", "LeftMouseButton")
        self.samples = []
        self.user32 = ctypes.windll.user32
        self.user32.GetForegroundWindow.restype = ctypes.c_void_p
        self.user32.GetWindowThreadProcessId.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        self.handle = unreal.register_slate_post_tick_callback(self.sample)

    def clicked(self):
        self.clicks += 1

    def sample(self, _delta=0.0):
        point, clip, pid = Point(), Rect(), ctypes.c_ulong()
        self.user32.GetCursorPos(ctypes.byref(point))
        self.user32.GetClipCursor(ctypes.byref(clip))
        hwnd = self.user32.GetForegroundWindow()
        self.user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        mouse = self.pc.get_mouse_position()
        self.samples.append({
            "t": time.monotonic(),
            "osCursor": [point.x, point.y],
            "osClip": [clip.left, clip.top, clip.right, clip.bottom],
            "foregroundPid": pid.value,
            "pieMouse": list(mouse[-2:]) if mouse else None,
            "q": self.pc.is_input_key_down(self.keyboard),
            "left": self.pc.is_input_key_down(self.game_button),
            "uiClicks": self.clicks,
        })

    def save(self, file, clear=False):
        self.sample()
        Path(file).write_text(json.dumps({"pid": os.getpid(), "samples": self.samples}), encoding="utf-8")
        if clear:
            self.samples.clear()

    def stop(self):
        unreal.unregister_slate_post_tick_callback(self.handle)
        self.button.on_clicked.remove_callable(self.clicked)
        self.viewport.remove_widget(self.button)
