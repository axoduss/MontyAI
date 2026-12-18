"""Calcolo dei giorni fino a una data del calendario."""
from datetime import date
import re
from typing import Any, Dict

from .base import BaseSkill


MONTHS = ("gennaio", "febbraio", "marzo", "aprile", "maggio", "giugno",
          "luglio", "agosto", "settembre", "ottobre", "novembre", "dicembre")
HOLIDAYS = {"natale": (12, 25), "capodanno": (1, 1), "epifania": (1, 6),
            "ferragosto": (8, 15), "halloween": (10, 31)}


def days_until(target: str, today: date) -> Dict[str, Any]:
    """Conta i giorni di calendario, escludendo oggi."""
    text = target.strip().casefold().removeprefix("il ").removeprefix("la ")
    if text in HOLIDAYS:
        month, day = HOLIDAYS[text]
        year = None
    else:
        match = re.fullmatch(r"(\d{1,2})\s+(" + "|".join(MONTHS) + r")(?:\s+(\d{4}))?", text)
        iso = re.fullmatch(r"(\d{4})-(\d{2})-(\d{2})", text)
        if match:
            day, month, year = int(match[1]), MONTHS.index(match[2]) + 1, int(match[3]) if match[3] else None
        elif iso:
            year, month, day = map(int, iso.groups())
        else:
            raise ValueError("Data non riconosciuta")
    if year is not None:
        target_date = date(year, month, day)
    else:
        target_date = None
        for candidate_year in range(today.year, min(today.year + 9, 10000)):
            try:
                candidate = date(candidate_year, month, day)
            except ValueError:
                continue
            if candidate >= today:
                target_date = candidate
                break
        if target_date is None:
            raise ValueError("Data non valida")
    return {"target": target, "date": target_date.isoformat(), "days": (target_date - today).days}


def calendar_speech(data: Dict[str, Any]) -> str:
    target = data["target"].strip()
    day_count = data["days"]
    if target.casefold() in HOLIDAYS:
        destination = "a " + target.capitalize()
    else:
        target_date = date.fromisoformat(data["date"])
        destination = f"al {target_date.day} {MONTHS[target_date.month - 1]} {target_date.year}"
    if day_count == 0:
        return f"Oggi è {target}." if target.casefold() in HOLIDAYS else "La data richiesta è oggi."
    if day_count < 0:
        elapsed = abs(day_count)
        unit = "giorno" if elapsed == 1 else "giorni"
        return f"La data richiesta è passata da {elapsed} {unit}."
    return f"Manca 1 giorno {destination}." if day_count == 1 else f"Mancano {day_count} giorni {destination}."


class CalendarSkill(BaseSkill):
    name = "get_days_until"
    description = ("Calcola quanti giorni mancano a una data o ricorrenza, per esempio "
                   "Natale. Usala per domande sul tempo rimanente fino a una data.")
    params_schema = {"target": "data o ricorrenza richiesta, per esempio Natale o 25 dicembre (obbligatorio)"}
    example = '{"cmd":"use_skill","params":{"skill":"get_days_until","target":"Natale"}}'

    def format_result(self, data: Dict[str, Any]) -> str:
        return f"Giorni fino a {data['target']} ({data['date']}): {data['days']}"

    async def execute(self, target: str = "", **kwargs) -> Dict[str, Any]:
        try:
            return {"success": True, "data": days_until(target, date.today())}
        except ValueError as exc:
            return {"success": False, "error": str(exc)}
