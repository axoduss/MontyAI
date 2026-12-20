import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest.mock import AsyncMock, patch

fake_whisper = types.ModuleType("faster_whisper")
fake_whisper.WhisperModel = lambda *args, **kwargs: object()
with patch.dict(sys.modules, {"faster_whisper": fake_whisper}):
    import server

import monty_profile
from monty_llm import build_tools, extract_memory_calls


def call(name, arguments):
    return {"function": {"name": name, "arguments": arguments}}


class NativeMemoryTests(unittest.IsolatedAsyncioTestCase):
    async def test_clarification_answer_keeps_its_context(self):
        responses = [
            {"message": {"tool_calls": [
                call("remember_information", {"information": "Il mio compleanno è [data di compleanno]"})
            ]}},
            {"message": {"tool_calls": [
                call("remember_information", {"information": "Il compleanno di Andrea è il 20 settembre 1988."})
            ]}},
        ]
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "memory.md"
            with patch.object(monty_profile, "MEMORY_PATH", str(path)), \
                 patch.object(monty_profile, "SOUL_PATH", str(Path(directory) / "soul.md")), \
                 patch.object(server, "LLM_PROVIDER", "ollama"), \
                 patch.object(server.ollama_client, "chat", side_effect=responses), \
                 patch.object(server, "set_robot_state", AsyncMock()), \
                 patch.object(server.robot, "pending_memory_question", ""), \
                 patch.object(server.robot, "pending_memory_at", 0), \
                 patch.object(server.robot, "log_event"):
                await server._core_pipeline("Quand’è il mio compleanno?")
                await server._core_pipeline("20 settembre 1988")
            memory = path.read_text(encoding="utf-8")
            self.assertIn("Quand’è il mio compleanno?", memory)
            self.assertIn("20 settembre 1988", memory)
            self.assertNotIn("[data di compleanno]", memory)

    def test_tool_and_mixed_calls(self):
        names = {tool["function"]["name"] for tool in build_tools([])}
        self.assertIn("remember_information", names)
        stop = call("stop", {})
        memories, remaining = extract_memory_calls([
            call("remember_information", {"information": "Andrea ama il caffè."}), stop])
        self.assertEqual(memories, ["Andrea ama il caffè."])
        self.assertEqual(remaining, [stop])
        with self.assertRaises(ValueError):
            extract_memory_calls([call("remember_information", {"information": ""})])

    async def test_native_memory_is_written_before_confirmation(self):
        response = {"message": {"tool_calls": [
            call("remember_information", {"information": "Il mio compleanno è il 20 settembre"})
        ]}}
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "memory.md"
            with patch.object(monty_profile, "MEMORY_PATH", str(path)), \
                 patch.object(monty_profile, "SOUL_PATH", str(Path(directory) / "soul.md")), \
                 patch.object(server, "LLM_PROVIDER", "ollama"), \
                 patch.object(server.ollama_client, "chat", return_value=response), \
                 patch.object(server, "set_robot_state", AsyncMock()), \
                 patch.object(server.robot, "log_event") as log_event:
                await server._core_pipeline("Il mio compleanno è il 20 settembre")
            self.assertIn("20 settembre", path.read_text(encoding="utf-8"))
            speeches = [args[0][1]["text"] for args in log_event.call_args_list
                        if args[0][0] == "dialogue_response"]
            self.assertTrue(any("Ho salvato" in speech for speech in speeches))
