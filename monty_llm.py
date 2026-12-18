"""Schemi e conversione delle chiamate native Ollama per Monty."""

import inspect
import json
from typing import get_args, get_type_hints


def field(kind, description, **constraints):
    return {"type": kind, "description": description, **constraints}


def integer(description, minimum, maximum):
    return field("integer", description, minimum=minimum, maximum=maximum)


RGB = {c: integer(c, 0, 255) for c in ("r", "g", "b")}
DURATION = integer("Durata in millisecondi", 1, 60000)
LINES = {f"line{i}": field("string", f"Riga {i}", maxLength=31) for i in range(1, 5)}
MOTION = {"speed": integer("Velocità", 0, 255),
          "duration_ms": integer("Durata in millisecondi", 1, 10000)}
MEMORY_TOOL = "remember_information"
ROBOT_TOOLS = {
    "set_led": ("Imposta il colore di tutti i LED", RGB, ["r", "g", "b"]),
    "set_single_led": ("Imposta un singolo LED quando l'utente indica il suo indice", {**RGB, "led": integer("Indice del singolo LED richiesto", 0, 19)}, ["led", "r", "g", "b"]),
    "set_led_zone": ("Colore di una zona", {**RGB, "zone": field("string", "Zona", enum=["existing", "left", "right", "front", "all"]), "duration_ms": DURATION}, ["zone", "r", "g", "b"]),
    "set_led_effect": ("Effetto LED", {**RGB, "effect": field("string", "Effetto", enum=["rainbow", "breathe", "scanner", "blink", "none"]), "speed": integer("Velocità effetto", 1, 10), "duration_ms": DURATION}, ["effect"]),
    "set_led_brightness": ("Luminosità LED", {"brightness": integer("Luminosità", 5, 255)}, ["brightness"]),
    "set_led_pattern": ("Animazione LED", {
        "palette": field("array", "Colori RRGGBB", items={"type": "string"}, maxItems=10),
        "frames": field("array", "20 cifre per fotogramma", items={"type": "string"}, maxItems=15),
        "frame_ms": integer("Durata fotogramma", 30, 5000), "loop": field("boolean", "Ripeti")
    }, ["palette", "frames"]),
    "set_led_off": ("Spegni LED", {}, []),
    "set_led_auto": ("Ripristina LED automatici", {}, []),
    **{name: (description, MOTION, ["duration_ms"]) for name, description in (
        ("move_forward", "Avanza"), ("move_backward", "Arretra"),
        ("turn_left", "Gira a sinistra"), ("turn_right", "Gira a destra"))},
    "stop": ("Ferma il movimento", {}, []),
    "explore_control": ("Controlla esplorazione", {"action": field("string", "Azione", enum=["start", "pause", "resume", "stop"])}, ["action"]),
    "us_get_distance": ("Richiedi distanza frontale", {}, []),
    "us_set_mode": ("Imposta modalità ultrasuoni", {"mode": field("string", "Modalità", enum=["monitor", "follow", "scan"]), "speed": integer("Velocità follow", 160, 255)}, ["mode"]),
    "us_scan": ("Avvia scansione", {}, []),
    "us_stop_scan": ("Ferma scansione", {}, []),
    "us_stop_follow": ("Ferma follow", {}, []),
    "us_follow_config": ("Configura follow", {"speed": integer("Velocità", 160, 255), "target_cm": integer("Distanza", 30, 300)}, ["speed"]),
    "us_calibrate_yaw": ("Azzera orientamento", {}, []),
    "display_text": ("Mostra testo", {**LINES, "size": integer("Dimensione", 1, 3), "duration_ms": DURATION}, ["line1"]),
    "display_icon": ("Mostra icona", {"icon_id": integer("Icona", 0, 5), "text": field("string", "Testo", maxLength=31), "duration_ms": DURATION}, ["icon_id"]),
    "display_split": ("Mostra tre righe", {**{k: v for k, v in LINES.items() if k != "line4"}, "duration_ms": DURATION}, ["line1"]),
    "display_progress": ("Mostra avanzamento", {"percent": integer("Percentuale", 0, 100), "label": field("string", "Etichetta", maxLength=23), "duration_ms": DURATION}, ["percent"]),
    "display_look": ("Direzione occhi", {"direction": field("string", "Direzione", enum=["center", "left", "right", "up", "down"])}, ["direction"]),
    "display_expression": ("Espressione occhi", {"expression": field("string", "Espressione", enum=["neutral", "happy", "sad", "angry", "surprised", "sleepy", "thinking", "love", "wink", "skeptical", "excited", "confused"])}, ["expression"]),
}


def tool_schema(name, description, properties, required):
    return {"type": "function", "function": {
        "name": name, "description": description,
        "parameters": {"type": "object", "properties": properties,
                       "required": required, "additionalProperties": False}}}


def build_tools(skills):
    tools = [tool_schema(
        MEMORY_TOOL,
        "Salva nella memoria di lungo periodo un fatto personale stabile o una "
        "informazione durevole che Andrea chiede di ricordare. Include compleanni, "
        "nomi e preferenze. Copia una frase completa dalla richiesta dell'utente "
        "o dal contesto degli eventi. Non salvare domande, segnaposto o dati mancanti.",
        {"information": field("string", "Ricordo completo e autonomo", maxLength=320)},
        ["information"],
    )]
    for skill in skills:
        hints = get_type_hints(skill.execute)
        properties, required = {}, []
        for name, description in skill.params_schema.items():
            hint = hints.get(name, str)
            choices = get_args(hint) or (hint,)
            kind = next(({str: "string", int: "integer", float: "number", bool: "boolean"}[t]
                         for t in choices if t in (str, int, float, bool)), "string")
            properties[name] = field(kind, description)
            if "obbligatorio" in description.lower():
                required.append(name)
        tools.append(tool_schema(skill.name, skill.description, properties, required))
    for name, (description, properties, required) in ROBOT_TOOLS.items():
        tools.append(tool_schema(name, description, properties, required))
    return tools


def extract_memory_calls(calls):
    """Separate validated memory proposals from robot and skill calls."""
    memories, remaining = [], []
    for call in calls:
        function = call["function"]
        if function["name"] != MEMORY_TOOL:
            remaining.append(call)
            continue
        arguments = function.get("arguments", {})
        if isinstance(arguments, str):
            arguments = json.loads(arguments)
        if not isinstance(arguments, dict) or set(arguments) != {"information"}:
            raise ValueError("Argomenti non validi per remember_information")
        information = arguments["information"]
        if not isinstance(information, str) or not information.strip() or len(information.strip()) > 320:
            raise ValueError("Ricordo non valido")
        memories.append(information.strip())
    return memories, remaining


def validate_value(value, schema):
    kind = schema["type"]
    valid = {"string": isinstance(value, str), "integer": type(value) is int,
             "number": type(value) in (int, float), "boolean": type(value) is bool,
             "array": isinstance(value, list)}[kind]
    if not valid:
        return False
    if "enum" in schema and value not in schema["enum"]:
        return False
    if kind in ("integer", "number"):
        return schema.get("minimum", float("-inf")) <= value <= schema.get("maximum", float("inf"))
    if kind == "string":
        return len(value) <= schema.get("maxLength", float("inf"))
    if kind == "array":
        return len(value) <= schema.get("maxItems", float("inf")) and all(
            validate_value(item, schema["items"]) for item in value)
    return True


def convert_calls(calls, tools, skill_names):
    """Converte tutte le chiamate solo se l'intero gruppo è valido."""
    schemas = {tool["function"]["name"]: tool["function"]["parameters"] for tool in tools}
    commands = []
    for call in calls:
        function = call["function"]
        name, arguments = function["name"], function.get("arguments", {})
        if isinstance(arguments, str):
            arguments = json.loads(arguments)
        if name not in schemas or not isinstance(arguments, dict):
            raise ValueError("Strumento o argomenti non validi")
        schema = schemas[name]
        properties = schema["properties"]
        if (set(arguments) - set(properties) or set(schema["required"]) - set(arguments)
                or any(not validate_value(value, properties[key]) for key, value in arguments.items())):
            raise ValueError(f"Argomenti non validi per {name}")
        if name in skill_names:
            commands.append({"cmd": "use_skill", "params": {"skill": name, **arguments}})
        else:
            commands.append({"cmd": "set_led" if name == "set_single_led" else name, "params": arguments})
    return commands
