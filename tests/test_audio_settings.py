"""Tests del cambio audio senza caricare modelli reali. Eseguire con unittest."""
import json
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest.mock import patch

fake_whisper = types.ModuleType("faster_whisper")
fake_whisper.WhisperModel = lambda *args, **kwargs: object()
with patch.dict(sys.modules, {"faster_whisper": fake_whisper}):
    import server


class AudioSettingsTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.path = Path(self.temp.name) / "audio_settings.json"
        self.original = server.audio_runtime
        self.addCleanup(setattr, server, "audio_runtime", self.original)
        self.patches = [
            patch.object(server, "AUDIO_SETTINGS_PATH", self.path),
            patch.object(server, "available_tts_voices", return_value={"a": Path("a"), "b": Path("b")}),
            patch.object(server, "render_piper_voice", return_value=(b"\x00\x00", 16000)),
        ]
        for item in self.patches:
            item.start()
            self.addCleanup(item.stop)
        server.audio_runtime = server.AudioRuntime("a", "base", "it", object())

    async def test_switch_persists_and_publishes_loaded_model(self):
        model = object()
        with patch.object(server, "WhisperModel", return_value=model):
            result = await server.update_audio_settings(server.AudioSettings(
                tts_voice="b", stt_model="small", stt_language="auto"
            ))
        self.assertEqual(result["tts_voice"], "b")
        self.assertIs(server.audio_runtime.whisper, model)
        self.assertEqual(json.loads(self.path.read_text())["stt_language"], "auto")

    async def test_failed_whisper_load_keeps_previous_settings(self):
        previous = server.audio_runtime
        with patch.object(server, "WhisperModel", side_effect=RuntimeError("load failed")):
            with self.assertRaises(server.HTTPException):
                await server.update_audio_settings(server.AudioSettings(
                    tts_voice="b", stt_model="small", stt_language="it"
                ))
        self.assertIs(server.audio_runtime, previous)
        self.assertFalse(self.path.exists())

    async def test_failed_voice_check_keeps_previous_settings(self):
        previous = server.audio_runtime
        with patch.object(server, "render_piper_voice", side_effect=ValueError("Piper failed")):
            with self.assertRaises(server.HTTPException):
                await server.update_audio_settings(server.AudioSettings(
                    tts_voice="b", stt_model="base", stt_language="it"
                ))
        self.assertIs(server.audio_runtime, previous)
        self.assertFalse(self.path.exists())

    async def test_failed_write_keeps_previous_settings(self):
        previous = server.audio_runtime
        with patch.object(Path, "write_text", side_effect=OSError("write failed")):
            with self.assertRaises(server.HTTPException):
                await server.update_audio_settings(server.AudioSettings(
                    tts_voice="b", stt_model="base", stt_language="it"
                ))
        self.assertIs(server.audio_runtime, previous)
        self.assertFalse(self.path.exists())


if __name__ == "__main__":
    unittest.main()
