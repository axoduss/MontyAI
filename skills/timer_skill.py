"""Skill: Timer/countdown."""

import asyncio
import logging
from typing import Any, Dict
from .base import BaseSkill

log = logging.getLogger("robot.skills.timer")


class TimerSkill(BaseSkill):
    name = "set_timer"
    description = "Imposta un timer (max 300 secondi)"
    params_schema = {"seconds": "durata in secondi (obbligatorio)"}
    example = '{"cmd":"use_skill","params":{"skill":"set_timer","seconds":30}}'

    def __init__(self):
        self._tasks: set[asyncio.Task] = set()

    def format_result(self, data: Dict[str, Any]) -> str:
        return f"Timer impostato: {data.get('seconds', 0)} secondi"

    async def execute(self, seconds: int = 10, on_complete=None, **kwargs) -> Dict[str, Any]:
        seconds = max(1, min(300, int(seconds)))
        if on_complete is None:
            return {"success": False, "error": "Notifica di fine timer non configurata"}

        task = asyncio.create_task(self._wait_and_notify(seconds, on_complete))
        self._tasks.add(task)
        task.add_done_callback(self._tasks.discard)

        return {
            "success": True,
            "data": {
                "seconds": seconds,
                "message": f"Timer di {seconds} secondi avviato",
                "timer_started": True,
            }
        }

    async def _wait_and_notify(self, seconds: int, on_complete) -> None:
        try:
            await asyncio.sleep(seconds)
            await on_complete(seconds)
        except asyncio.CancelledError:
            raise
        except Exception:
            log.exception("Errore alla scadenza del timer di %d secondi", seconds)
