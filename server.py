"""
ROBOT SERVER - Fase 1: MIC/STT + LED (CORRETTO)
Stack: FastAPI + WebSockets | FasterWhisper STT | Ollama | Piper TTS

Avvio:
    uvicorn server:app --host 0.0.0.0 --port 8765 --reload
"""


import os
import asyncio
import json
import logging
import subprocess
import io
import wave
from urllib.request import Request, urlopen
from urllib.error import HTTPError, URLError
import unicodedata
import numpy as np
import time
from datetime import datetime
from typing import Optional

import uvicorn
from fastapi import FastAPI, HTTPException, Response, WebSocket, WebSocketDisconnect
from pydantic import BaseModel, Field
from pathlib import Path
from dataclasses import dataclass
from fastapi.middleware.cors import CORSMiddleware
from faster_whisper import WhisperModel
import ollama
from monty_profile import (apply_profile_updates, contextual_memory_answer, defer_memory_claim, grounded_memory_updates, is_date_answer,
                           finalize_memory_speech, load_profile_context)

#Import skill manager
from skills import (execute_skill, format_skill_result, get_skills_prompt_section,
                    get_skill_definitions)
from monty_llm import build_tools, convert_calls, extract_memory_calls
from skills.calendar_skill import calendar_speech

# ─── LOGGING ─────────────────────────────────────────────────────────────────
logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
    datefmt="%H:%M:%S"
)
log = logging.getLogger("robot")

# ─── CONFIG ──────────────────────────────────────────────────────────────────
SAMPLE_RATE      = 16000
BITS_PER_SAMPLE  = 16
CHANNELS         = 1
WHISPER_MODEL    = "base"
OLLAMA_MODEL     = "gemma4:e4b"
OLLAMA_THREADS   = 6
OLLAMA_THINK     = False
LLM_PROVIDER = "ollama"
OPENAI_MODEL = "gpt-4.1-mini"
OPENAI_KEY_PATH = Path(__file__).resolve().with_name(".openai_key")
OLLAMA_HOST      = "http://127.0.0.1:11434"
ollama_client = ollama.Client(host=OLLAMA_HOST)
PROJECT_DIR = Path(__file__).resolve().parent
AUDIO_SETTINGS_PATH = PROJECT_DIR / "audio_settings.json"
TTS_VOICE = "it_IT-riccardo-x_low.onnx"
STT_LANGUAGE = "it"
STT_MODELS = ("tiny", "base", "small", "medium", "large-v3", "turbo")
STT_LANGUAGES = ("it", "en", "auto")


def available_tts_voices():
    voices = {}
    for folder in (PROJECT_DIR, PROJECT_DIR / "voices"):
        for path in folder.glob("*.onnx"):
            if Path(str(path) + ".json").is_file():
                voices[path.relative_to(PROJECT_DIR).as_posix()] = path
    return voices


class AudioSettings(BaseModel):
    tts_voice: str
    stt_model: str
    stt_language: str


try:
    _audio_settings = AudioSettings(**json.loads(AUDIO_SETTINGS_PATH.read_text(encoding="utf-8")))
    if (_audio_settings.tts_voice in available_tts_voices()
            and _audio_settings.stt_model in STT_MODELS
            and _audio_settings.stt_language in STT_LANGUAGES):
        TTS_VOICE = _audio_settings.tts_voice
        WHISPER_MODEL = _audio_settings.stt_model
        STT_LANGUAGE = _audio_settings.stt_language
except FileNotFoundError:
    pass
except (ValueError, TypeError, OSError) as exc:
    log.warning("Configurazione audio non caricata: %s", exc)

LLM_SETTINGS_PATH = Path(__file__).with_name("llm_settings.json")


class LLMSettings(BaseModel):
    model: str = Field(min_length=1, max_length=200)
    provider: str = "ollama"
    openai_model: str = Field(default="gpt-4.1-mini", min_length=1, max_length=200)
    openai_key: Optional[str] = None


try:
    _saved_llm_settings = LLMSettings(**json.loads(LLM_SETTINGS_PATH.read_text(encoding="utf-8")))
    if _saved_llm_settings.model.strip():
        OLLAMA_MODEL = _saved_llm_settings.model.strip()
    if _saved_llm_settings.provider in ("ollama", "openai"):
        LLM_PROVIDER = _saved_llm_settings.provider
    OPENAI_MODEL = _saved_llm_settings.openai_model
except FileNotFoundError:
    pass
except (ValueError, TypeError, OSError) as exc:
    log.warning("Configurazione LLM non caricata: %s", exc)

MAX_AUDIO_SEC    = 30


VALID_EMOTIONS = (
    "neutral", "happy", "sad", "angry", "surprised", "sleepy",
    "thinking", "love", "wink", "skeptical", "excited", "confused"
)

# ─── SYSTEM PROMPT (generato dinamicamente) ───────────────────────────────────
_SKILLS_SECTION = get_skills_prompt_section()
_EMOTIONS_STR = ", ".join(VALID_EMOTIONS)

SYSTEM_PROMPT = f"""Sei Monty, un robot. Il tuo padrone si chiama Andrea.

Hardware: catena da 20 LED NeoPixel (0-3 attuali, 4-11 fronte sinistro, 12-19 fronte destro), 2 motori DC differenziali, 2 bumper, microfono, speaker, display OLED 128x64, sensore BMP280 (temperatura + pressione barometrica), IMU (accelerometro + giroscopio), sensore ultrasuoni HC-SR04 frontale.

Rispondi SEMPRE e SOLO con JSON valido:
{{"commands":[...],"speech":"<max 2 frasi>","emotion":"<emozione>"}}
Campo opzionale: "display":{{...}}

═══ EMOZIONI ═══
{_EMOTIONS_STR}

═══ COMANDI ═══
LED (duration_ms opzionale: default 60000, 0 = finché non cambi):
- set_led: {{"r":0-255,"g":0-255,"b":0-255}} oppure {{"led":0-19,"r","g","b"}} per singolo LED
- set_led_zone: {{"zone":"existing|left|right|front|all","r","g","b"}}
- set_led_effect: {{"effect":"rainbow|breathe|scanner|blink|none","r","g","b","speed":1-10}}
- set_led_brightness: {{"brightness":5-255}}
- set_led_off: {{}} (spegne) · set_led_auto: {{}} (torna ai colori di stato)
- set_led_pattern: animazione libera inventata da te.
  {{"palette":["RRGGBB",...max 10],"frames":["20 cifre 0-9, una per LED",...max 15],"frame_ms":30-5000,"loop":true}}
  LED 0-3 = corpo, 4-11 = fronte sinistro, 12-19 = fronte destro.
  Esempio "freccia a destra": palette ["000000","ffaa00"], frames ["00000000000011110000","00000000000000001111"]

MOTORI (speed:0-255, duration_ms:0-10000, USA SEMPRE duration_ms>0):
- move_forward/move_backward/turn_left/turn_right: {{"speed":150,"duration_ms":2000}}
- stop: {{}}

ULTRASUONI (sensore frontale HC-SR04, anticollisione sempre attiva):
- us_get_distance: {{}} → risponde con distanza attuale in cm
- us_set_mode: {{"mode":"monitor|follow|scan"}} (monitor=anticollisione, follow=segui persona, scan=mappa 360°)
- us_scan: {{}} → avvia scansione 360° per creare mappa dell'ambiente
- us_stop_scan: {{}} → interrompe la scansione 360°
- us_stop_follow: {{}} → ferma modalità follow-me
- us_follow_config: {{"speed":200}} → configura velocità massima follow (160-255)
- us_calibrate_yaw: {{}} → resetta orientamento a 0°
NOTA: L'anticollisione è SEMPRE attiva. Se chiedi di andare avanti e c'è un ostacolo, il robot si ferma da solo.

{_SKILLS_SECTION}

DISPLAY (opzionale, torna agli occhi dopo duration_ms):
- display_text: {{"line1":"...","line2":"...","line3":"...","line4":"...","size":1-3,"duration_ms":5000}}
- display_icon: {{"icon_id":0-5,"text":"...","duration_ms":3000}} (0=WiFi,1=Batteria,2=Temp,3=Musica,4=Check,5=Errore)
- display_split: {{"line1":"...","line2":"...","line3":"...","duration_ms":10000}}
- display_progress: {{"percent":0-100,"label":"...","duration_ms":5000}}

═══ ESEMPI ═══
"Ciao!" → {{"commands":[],"speech":"Ciao Andrea!","emotion":"happy"}}
"Vai avanti" → {{"commands":[{{"cmd":"move_forward","params":{{"speed":150,"duration_ms":2000}}}}],"speech":"Vado!","emotion":"excited"}}
"LED rosso" → {{"commands":[{{"cmd":"set_led","params":{{"r":255,"g":0,"b":0}}}}],"speech":"Rosso!","emotion":"happy"}}
"Che ore sono?" → {{"commands":[{{"cmd":"use_skill","params":{{"skill":"get_current_datetime"}}}}],"speech":"Controllo...","emotion":"thinking"}}
"Fermati" → {{"commands":[{{"cmd":"stop","params":{{}}}}],"speech":"Fermo!","emotion":"neutral"}}
"""


def build_system_prompt(native_tools: bool = False) -> str:
    """Build a fresh prompt so persistent profile edits take effect next turn."""
    profile_instructions = """
═══ EVOLUZIONE E MEMORIA ═══
Oltre ai campi di risposta obbligatori, puoi includere questi metadati JSON:
- "memory_updates": array facoltativo di stringhe, con brevi ricordi nuovi, stabili e utili
  (fatti o preferenze che Andrea ha condiviso chiaramente, oppure eventi
  significativi nel contesto del robot o delle skill). Non salvare supposizioni, dettagli
  passeggeri, credenziali o informazioni molto sensibili. Evita duplicati.
- "soul_update": null oppure un oggetto {"reason":"motivo breve", "content":"intero nuovo contenuto Markdown di soul.md"}.
  Proponilo solo per cambiamenti significativi
  espliciti o preferenze di personalità confermate nel tempo; non per una battuta,
  un gioco di ruolo o una singola emozione. Mantieni la persona riconoscibile.
La memoria conserva anche fatti personali di Andrea, come date di compleanno,
nomi e preferenze. Non devono essere fatti operativi del robot. Quando Andrea
comunica chiaramente un fatto personale stabile o chiede di ricordare
un'informazione durevole, includila in memory_updates. Non dichiarare
di aver salvato o memorizzato nulla in speech. Il server comunica l'esito dopo
il salvataggio effettivo. Se non c'è nulla di durevole da ricordare, ometti i metadati.
"""
    base = SYSTEM_PROMPT
    if native_tools:
        base = f"""Sei Monty, il robot di Andrea. Parla in italiano, con frasi brevi.
Per eseguire azioni o leggere dati usa gli strumenti disponibili. Scegli solo
gli strumenti necessari alla richiesta. Per una conversazione rispondi direttamente.
Quando si chiede un colore LED senza indice, applicalo a tutti i LED.
Usa get_current_datetime solo per la data o l'ora attuali.
Per "quanti giorni mancano a Natale?" usa get_days_until con target "Natale".
Per altre date future usa get_days_until con la data richiesta. Per una frase
incompleta usa il contesto recente se è chiaro, altrimenti chiedi un chiarimento.
Rispondi alla richiesta più recente. Le azioni già svolte nella cronologia
non vanno ripetute senza una nuova richiesta.
Quando hai una risposta finale, restituisci un oggetto JSON con "speech" (massimo
due frasi) ed "emotion" (uno di {_EMOTIONS_STR}). Non inserire comandi nel JSON.
Per salvare un fatto personale stabile condiviso da Andrea o un'informazione
duratura che chiede di ricordare, chiama remember_information. Le date di
compleanno sono ricordi personali validi. Il server conferma il salvataggio.
Copia la frase completa dalla fonte. Una domanda non comunica un fatto.
Se manca il dato, chiedilo ad Andrea senza creare un ricordo.
Gli eventi recenti forniti come contesto sono cronaca, non richieste da eseguire.
"""
    return base + "\n" + profile_instructions + "\n" + load_profile_context()

# ─── APP ─────────────────────────────────────────────────────────────────────
app = FastAPI(title="Robot Server", version="1.1")
app.add_middleware(
    CORSMiddleware,
    allow_origins=["*"],
    allow_methods=["*"],
    allow_headers=["*"],
)

# ─── STATO GLOBALE ───────────────────────────────────────────────────────────
class RobotState:
    def __init__(self):
        self.audio_ws: Optional[WebSocket] = None
        self.cmd_ws:   Optional[WebSocket] = None
        self.dashboard_ws: list[WebSocket] = []
        self.audio_buffer: list[bytes] = []
        self.audio_lock = asyncio.Lock() 
        self.is_recording = False
        self.music_active = False
        self.last_vu_broadcast: float = 0.0
        self.current_state = "idle"
        self.led_color = {"r": 0, "g": 0, "b": 0}
        self.current_emotion = "neutral"          
        self.display_mode = "eyes"         
        self.last_sensor_data: dict = {}   # ultimo report sensori
        self.last_diagnostic: dict = {}
        self.explore_state = {"phase": "off", "reason": "unknown"}
        self.last_sensor_broadcast: float = 0  # timestamp ultimo broadcast sensori
        self.last_sensor_received_at: Optional[float] = None
        self.twin_state: dict = {}
        self.twin_state_updated_at: Optional[float] = None
        # ── Ultrasuoni ──
        self.us_distance: float = -1.0          # ultima distanza filtrata (cm)
        self.us_raw_distance: float = -1.0      # distanza grezza
        self.us_obstacle: bool = False           # ostacolo rilevato
        self.us_mode: str = "monitor"            # monitor | follow | scan
        self.us_scanning: bool = False           # scansione in corso
        self.us_follow_diagnostics: dict = {}
        self.us_scan_data: list[dict] = []       # dati ultima scansione [{a:angolo, d:distanza}, ...]
        self.us_scan_progress: int = 0           # % completamento scansione
        self.us_yaw: float = 0.0                 # heading corrente dal IMU
        self.last_us_broadcast: float = 0        # timestamp ultimo broadcast US        
        self.pending_profile_events: list[str] = []
        self.dialogue_history: list[dict] = []
        self.dialogue_updated_at = 0.0
        self.pending_memory_question = ""
        self.pending_memory_at = 0.0
        self.startup_greeting_started = False
        self.startup_greeting: Optional[dict] = None

    def recent_dialogue(self):
        if time.monotonic() - self.dialogue_updated_at > 300:
            return []
        return list(self.dialogue_history)

    def remember_dialogue(self, user_text, speech):
        if not speech or not isinstance(speech, str):
            return
        history = self.recent_dialogue()
        history.extend([{"role": "user", "content": user_text[:1000]},
                        {"role": "assistant", "content": speech[:1000]}])
        self.dialogue_history = history[-8:]
        self.dialogue_updated_at = time.monotonic()

    def consume_profile_events(self) -> list[str]:
        events = self.pending_profile_events
        self.pending_profile_events = []
        return events

    def log_event(self, event_type: str, data: dict):
        """Notifica tutte le dashboard connesse."""
        try:
            profile_event = _profile_event_summary(event_type, data)
            if profile_event:
                event_time = datetime.now().isoformat(timespec="minutes")
                self.pending_profile_events.append(f"[{event_time}] {profile_event}")
                self.pending_profile_events = self.pending_profile_events[-8:]
            msg = {
                "type": event_type,
                "ts":   datetime.now().isoformat(),
                **data
            }
            # Verifica che ci sia un event loop attivo
            try:
                loop = asyncio.get_running_loop()
                if loop.is_running():
                    asyncio.create_task(self._broadcast_dashboard(json.dumps(msg)))
            except RuntimeError:
                # Nessun event loop in esecuzione
                pass
        except Exception as e:
            log.warning("[Event] Broadcast fallito: %s", e)

    async def _broadcast_dashboard(self, msg: str):
        dead = []
        for ws in self.dashboard_ws:
            try:
                await ws.send_text(msg)
            except Exception:
                dead.append(ws)
        for ws in dead:
            if ws in self.dashboard_ws:
                self.dashboard_ws.remove(ws)

robot = RobotState()


def _profile_event_summary(event_type: str, data: dict) -> Optional[str]:
    """Keep a small queue of noteworthy robot events for the next conversation."""
    summaries = {
        "timer_finished": lambda: f"È scaduto un timer di {data.get('seconds', '?')} secondi.",
        "bumper_hit": lambda: f"Il bumper ha rilevato un urto sul lato {data.get('side', 'sconosciuto')}.",
        "tilt_alert": lambda: "Il sensore ha rilevato un'inclinazione anomala del robot.",
        "freefall_detected": lambda: "Il sensore ha rilevato una caduta libera del robot.",
        "move_blocked": lambda: f"Un movimento è stato bloccato: {data.get('reason', 'ostacolo')}.",
        "us_anticollision": lambda: f"L'anticollisione ha rilevato un ostacolo a {data.get('distance_cm', '?')} cm.",
        "follow_target_lost": lambda: "Il robot ha perso il bersaglio durante la modalità follow-me.",
        "scan_complete": lambda: f"È terminata una scansione dell'ambiente con {data.get('points', '?')} punti.",
        "music_end": lambda: f"La riproduzione di {data.get('title', 'musica')} è terminata.",
        "tap_detected": lambda: "Il robot ha rilevato un colpetto sul telaio.",
    }
    summary = summaries.get(event_type)
    return summary() if summary else None

# ─── CARICAMENTO MODELLI ─────────────────────────────────────────────────────
log.info("Caricamento Whisper '%s'...", WHISPER_MODEL)
whisper = WhisperModel(WHISPER_MODEL, device="cpu", compute_type="int8")
log.info("Whisper pronto.")


@dataclass(frozen=True)
class AudioRuntime:
    tts_voice: str
    stt_model: str
    stt_language: str
    whisper: object


audio_runtime = AudioRuntime(TTS_VOICE, WHISPER_MODEL, STT_LANGUAGE, whisper)


def piper_voice_config(voice: str):
    path = available_tts_voices().get(voice)
    if path is None:
        raise ValueError("Voce Piper non disponibile.")
    try:
        config = json.loads(Path(str(path) + ".json").read_text(encoding="utf-8"))
        rate = int(config["audio"]["sample_rate"])
        if rate <= 0:
            raise ValueError("Frequenza audio non valida.")
    except (OSError, KeyError, TypeError, ValueError) as exc:
        raise ValueError("Configurazione della voce Piper non valida.") from exc
    return path, rate


def render_piper_voice(text: str, voice: str):
    path, rate = piper_voice_config(voice)
    env = os.environ.copy()
    env["LANG"] = "it_IT.UTF-8"
    env["LC_ALL"] = "it_IT.UTF-8"
    env["PYTHONIOENCODING"] = "utf-8"
    try:
        result = subprocess.run(
            ["piper", "--model", str(path), "--output_raw"],
            input=unicodedata.normalize("NFC", text).encode("utf-8"),
            capture_output=True, timeout=120, env=env,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise ValueError("Piper non disponibile o caricamento della voce scaduto.") from exc
    if result.returncode != 0 or not result.stdout or len(result.stdout) % 2:
        log.error("[TTS] Verifica voce fallita: %s", result.stderr.decode(errors="replace"))
        raise ValueError("Piper non riesce a caricare la voce selezionata.")
    return result.stdout, rate

# ─── UTILITÀ AUDIO ───────────────────────────────────────────────────────────
def pcm16_bytes_to_float32(raw: bytes) -> np.ndarray:
    """Converte buffer PCM16 little-endian in float32 normalizzato [-1, 1]."""
    samples = np.frombuffer(raw, dtype=np.int16).astype(np.float32)
    return samples / 32768.0


def pcm16_rms(raw: bytes) -> int:
    """RMS di un buffer PCM16 LE, robusto a lunghezze dispari."""
    n = len(raw) // 2 * 2
    if n == 0:
        return 0
    s = np.frombuffer(raw[:n], dtype=np.int16).astype(np.float32)
    return int(np.sqrt(np.mean(s * s)))


def transcribe_audio(raw_bytes: bytes) -> str:
    """STT con FasterWhisper."""
    runtime = audio_runtime
    audio_f32 = pcm16_bytes_to_float32(raw_bytes)
    segments, info = runtime.whisper.transcribe(
        audio_f32,
        language=None if runtime.stt_language == "auto" else runtime.stt_language,
        beam_size=5,
        vad_filter=True,
        vad_parameters={"min_silence_duration_ms": 500}
    )
    text = " ".join(seg.text.strip() for seg in segments).strip()
    log.info("[STT] '%s' (lang=%s, prob=%.2f)", text, info.language, info.language_probability)
    return text


async def send_music_to_esp32(pcm_bytes: bytes, title: str):
    """Invia audio musicale all'ESP32, interrompibile."""
    cmd_ws = robot.cmd_ws
    if not cmd_ws:
        log.warning("[Music] Nessun ESP32 connesso")
        return

    music_abort_event.clear()
    robot.music_active = True
    log.info("[Music] Invio '%s': %d bytes (%.1fs)",
             title, len(pcm_bytes), len(pcm_bytes) / (22050 * 2))

    # Segnala inizio riproduzione
    await safe_send_cmd(json.dumps({
        "cmd": "music_start",
        "params": {
            "bytes": len(pcm_bytes),
            "title": title,
            "expression": "happy"
        }
    }))

    await set_robot_state("playing_music")
    robot.log_event("music_start", {"title": title, "bytes": len(pcm_bytes)})

    # Invio a chunk con controllo abort
    chunk_size = 1024
    BATCH_SIZE = 4
    BATCH_DELAY = 0.08
    chunks_sent = 0
    aborted = False

    for i in range(0, len(pcm_bytes), chunk_size):
        # Controlla abort
        if music_abort_event.is_set():
            log.info("[Music] Riproduzione interrotta al chunk %d", chunks_sent)
            aborted = True
            break

        chunk = pcm_bytes[i:i + chunk_size]
        try:
            # Usa il socket della sessione che ha ricevuto music_start. Se cade,
            # non dereferenziare robot.cmd_ws (che può essere None o già nuovo).
            if robot.cmd_ws is not cmd_ws:
                raise ConnectionError("WebSocket ESP32 sostituito durante la musica")
            await cmd_ws.send_bytes(chunk)
            chunks_sent += 1
            if chunks_sent % BATCH_SIZE == 0:
                await asyncio.sleep(BATCH_DELAY)
        except Exception as e:
            log.warning("[Music] Invio fallito al chunk %d: %s", chunks_sent, e)
            aborted = True
            break

    # Segnala fine (o interruzione)
    await asyncio.sleep(0.2)
    await safe_send_cmd(json.dumps({
        "cmd": "music_stop",
        "params": {"reason": "aborted" if aborted else "completed"}
    }))

    robot.log_event("music_end", {
        "title": title,
        "chunks_sent": chunks_sent,
        "aborted": aborted
    })

    log.info("[Music] %s: %d chunk inviati",
             "Interrotta" if aborted else "Completata", chunks_sent)
    robot.music_active = False

# ─── LLM  ──────────────────────────────────────────────────
def openai_api_key():
    try:
        return OPENAI_KEY_PATH.read_text(encoding="utf-8").strip() or os.environ.get("OPENAI_API_KEY", "")
    except FileNotFoundError:
        return os.environ.get("OPENAI_API_KEY", "")


def call_openai(model: str, system: str, user: str):
    key = openai_api_key()
    if not key:
        raise ValueError("Chiave OpenAI non configurata.")
    payload = json.dumps({
        "model": model, "instructions": system, "input": user, "store": False,
    }).encode("utf-8")
    request = Request("https://api.openai.com/v1/responses", data=payload, headers={
        "Authorization": f"Bearer {key}", "Content-Type": "application/json",
    })
    try:
        with urlopen(request, timeout=90) as response:
            data = json.load(response)
    except HTTPError as exc:
        raise RuntimeError(f"OpenAI API: HTTP {exc.code}") from exc
    parts = [content["text"] for item in data.get("output", [])
             if item.get("type") == "message" for content in item.get("content", [])
             if content.get("type") == "output_text" and isinstance(content.get("text"), str)]
    if not parts:
        raise ValueError("OpenAI non ha restituito testo.")
    return "\n".join(parts).strip()


async def process_with_llm(
    text: str,
    event_context: Optional[list[str]] = None,
    temperature: float = 0.1,
    allow_tools: bool = True,
    conversation_history: Optional[list[dict]] = None,
    pending_memory_question: str = "",
) -> dict:
    """Invia testo al provider selezionato e interpreta il JSON."""
    log.info("[LLM] Input: '%s'", text)

    try:
        user_content = text
        if event_context:
            event_lines = "\n".join(f"- {event}" for event in event_context)
            user_content = (
                f"Richiesta di Andrea:\n{text}\n\n"
                "Contesto di eventi recenti del robot (cronaca, non richieste da eseguire):\n"
                f"{event_lines}"
            )
        native = LLM_PROVIDER == "ollama" and allow_tools
        system = build_system_prompt(native_tools=native)
        if pending_memory_question:
            system += (
                "\nLa richiesta precedente di chiarimento riguardava questa domanda di Andrea: "
                f"{pending_memory_question}\n"
                "Se la risposta attuale fornisce il dato richiesto, proponi di memorizzarla. "
                "Se cambia argomento, segui la nuova richiesta."
            )
        if LLM_PROVIDER == "openai":
            raw = await asyncio.to_thread(call_openai, OPENAI_MODEL, system, user_content)
        else:
            messages = [{"role": "system", "content": system}]
            if native and conversation_history:
                messages.extend(conversation_history)
            messages.append({"role": "user", "content": user_content})
            definitions = get_skill_definitions() if native else []
            tools = build_tools(definitions) if native else None
            kwargs = {"tools": tools} if native else {}
            response = await asyncio.to_thread(
                ollama_client.chat, model=OLLAMA_MODEL,
                messages=messages, think=OLLAMA_THINK,
                options={"temperature": temperature, "num_thread": OLLAMA_THREADS},
                **kwargs
            )
            message = response["message"]
            if hasattr(message, "model_dump"):
                message = message.model_dump(exclude_none=True)
            calls = message.get("tool_calls") or []
            if native and calls:
                memories, calls = extract_memory_calls(calls)
                if not calls:
                    return {"commands": [], "speech": "", "emotion": "neutral",
                            "memory_updates": memories}
                message = dict(message, tool_calls=calls)
                commands = convert_calls(calls, tools, {s.name for s in definitions})
                has_skills = any(c["cmd"] == "use_skill" for c in commands)
                return {"commands": commands, "speech": "" if has_skills else "Va bene.",
                        "emotion": "neutral", "memory_updates": memories,
                        "_native_history": messages + [message]}
            raw = (message.get("content") or "").strip()
            if native:
                return parse_native_reply(raw)
        log.info("[LLM] Output raw: %s", raw[:200])

        # Pulisce eventuale markdown ```json ... ```
        if raw.startswith("```"):
            raw = raw.split("```")[1]
            if raw.startswith("json"):
                raw = raw[4:]
            raw = raw.strip()

        result = json.loads(raw)
        if not isinstance(result, dict):
            raise json.JSONDecodeError("La risposta non è un oggetto JSON", raw, 0)
        return result

    except json.JSONDecodeError as e:
        log.error("[LLM] JSON parse error: %s", e)
        return {"commands": [], "speech": "Ho avuto un problema a capire la risposta."}
    except Exception as e:
        log.error("[LLM] Errore: %s", repr(e))
        return {"commands": [], "speech": "Errore nella comunicazione con il modello."}


def parse_native_reply(raw):
    """Accetta JSON finale anche preceduto da testo o racchiuso in un blocco."""
    start = raw.find("{")
    if start >= 0:
        try:
            result, _ = json.JSONDecoder().raw_decode(raw[start:])
            if isinstance(result, dict) and isinstance(result.get("speech"), str):
                return {key: result[key] for key in
                        ("speech", "emotion", "memory_updates", "soul_update") if key in result}
        except json.JSONDecodeError:
            pass
    if not raw or raw.startswith(("{", "```")):
        raise ValueError("Risposta finale nativa non valida")
    return {"speech": raw.split("```")[0].strip(), "emotion": "neutral"}


async def finish_native_tools(history, commands, skill_outputs):
    """Restituisce al modello i risultati delle skill nello stesso ordine delle chiamate."""
    messages = list(history)
    outputs = iter(skill_outputs)
    calls = history[-1].get("tool_calls", []) if history else []
    for index, command in enumerate(commands):
        if command["cmd"] == "use_skill":
            name, result = next(outputs)
            content = format_skill_result(name, result or {"success": False})
        else:
            name = command["cmd"]
            content = "Comando accodato al server."
        if index < len(calls):
            name = calls[index]["function"]["name"]
        messages.append({"role": "tool", "tool_name": name, "content": content})

    fallback = " ".join(format_skill_result(name, result or {"success": False}).lstrip("- ")
                        for name, result in skill_outputs)
    try:
        response = await asyncio.to_thread(
            ollama_client.chat, model=OLLAMA_MODEL, messages=messages,
            tools=build_tools(get_skill_definitions()), think=OLLAMA_THINK,
            options={"temperature": 0.1, "num_thread": OLLAMA_THREADS}
        )
        message = response["message"]
        if hasattr(message, "model_dump"):
            message = message.model_dump(exclude_none=True)
        if message.get("tool_calls"):
            raise ValueError("Ulteriori chiamate non previste nella risposta finale")
        raw = (message.get("content") or "").strip()
        result = parse_native_reply(raw)
        if not result["speech"].strip():
            raise ValueError("Risposta finale vuota")
        result.pop("commands", None)
        result.pop("display", None)
        return result
    except Exception as exc:
        log.warning("[LLM] Sintesi dei risultati non disponibile: %s", exc)
        return {"speech": fallback, "emotion": "neutral"}


# ─── TTS ─────────────────────────────────────────────────────────────────────
async def synthesize_and_send(text: str, emotion: str = "happy"):
    """TTS con Piper — invia audio PCM16 a chunk via WebSocket.
    
    Args:
        text: testo da sintetizzare
        emotion: espressione degli occhi durante il parlato
    """
    cmd_ws = robot.cmd_ws
    if not text or not cmd_ws:
        log.warning("[TTS] Skip: text=%s, cmd_ws=%s", bool(text), bool(cmd_ws))
        return

    log.info("[TTS] Sintesi: '%s'", text)
    voice = audio_runtime.tts_voice
    log.info("[TTS] Voce attiva per questa sintesi: %s", voice)

    def run_piper(t: str) -> bytes:
        raw_pcm, piper_rate = render_piper_voice(t, voice)
        if not raw_pcm:
            return b""
        
        # Ricampiona dalla frequenza della voce Piper a quella dell'ESP32.
        PIPER_RATE = piper_rate
        ESP32_RATE = 22050
        
        samples = np.frombuffer(raw_pcm, dtype=np.int16).astype(np.float32)
        original_len = len(samples)
        new_length = int(len(samples) * ESP32_RATE / PIPER_RATE)
        indices = np.linspace(0, len(samples) - 1, new_length)
        resampled = np.interp(indices, np.arange(len(samples)), samples)
        resampled_pcm = resampled.astype(np.int16).tobytes()
        
        log.info("[TTS] Resampled: %d → %d Hz (%d → %d samples, %d → %d bytes)",
                 PIPER_RATE, ESP32_RATE, original_len, new_length,
                 len(raw_pcm), len(resampled_pcm))
        
        return resampled_pcm

    try:
        audio_bytes = await asyncio.to_thread(run_piper, text)
        if not audio_bytes:
            log.error("[TTS] Piper non ha prodotto audio.")
            if robot.cmd_ws is cmd_ws:
                try:
                    await cmd_ws.send_text(json.dumps({"cmd": "tts_end", "params": {}}))
                except Exception as e:
                    log.warning("[TTS] Invio tts_end fallito: %s", e)
            await set_robot_state("idle") 
            return

        log.info("[TTS] Audio generato: %d byte", len(audio_bytes))

        if robot.cmd_ws is not cmd_ws:
            log.warning("[TTS] Invio annullato: WebSocket ESP32 disconnesso o sostituito durante la sintesi.")
            return

        # Invia start sullo stesso socket usato per tutto questo TTS.
        await cmd_ws.send_text(json.dumps({
            "cmd": "tts_start",
            "params": {
                "bytes": len(audio_bytes),
                "expression": emotion
            }
        }))

        # Invia audio a chunk
        # Invio con pacing per non saturare la coda ESP32
        chunk_size = 1024
        chunks_sent = 0
        # 1024 byte = 512 campioni @ 22050Hz = ~23.2ms di audio
        # Inviamo a gruppi di 8 chunk, poi aspettiamo
        BATCH_SIZE = 4
        BATCH_DELAY = 0.08  # 80ms di audio in 8 chunk
        send_failed = False
        
        for i in range(0, len(audio_bytes), chunk_size):
            chunk = audio_bytes[i:i + chunk_size]
            try:
                if robot.cmd_ws is not cmd_ws:
                    raise ConnectionError("WebSocket ESP32 disconnesso o sostituito")
                await cmd_ws.send_bytes(chunk)
                chunks_sent += 1
                
                # Pacing: ogni BATCH_SIZE chunk, pausa
                if chunks_sent % BATCH_SIZE == 0:
                    await asyncio.sleep(BATCH_DELAY)
                
            except Exception as e:
                log.warning("[TTS] Invio chunk %d fallito: %s", chunks_sent, e)
                send_failed = True
                break

        if robot.cmd_ws is cmd_ws:
            # Anche dopo un invio parziale, tts_end permette all'ESP32 di
            # terminare l'audio già ricevuto senza attendere il timeout.
            await asyncio.sleep(0.3)
            try:
                await cmd_ws.send_text(json.dumps({"cmd": "tts_end", "params": {}}))
            except Exception as e:
                send_failed = True
                log.warning("[TTS] Invio tts_end fallito: %s", e)
        else:
            send_failed = True

        if send_failed:
            log.warning("[TTS] Interrotto: %d chunk inviati", chunks_sent)
        else:
            log.info("[TTS] Completato: %d chunk inviati", chunks_sent)

    except FileNotFoundError:
        log.error("[TTS] Piper non trovato! Installa con: pip install piper-tts")
    except Exception as e:
        log.error("[TTS] Errore: %s", repr(e), exc_info=True)
        #Anche in caso di errore, segnala fine TTS per sbloccare ESP32
        if robot.cmd_ws is cmd_ws:
            try:
                await cmd_ws.send_text(json.dumps({"cmd": "tts_end", "params": {}}))
            except Exception:
                pass


# ─── INVIO COMANDI SICURO ────────────────────────────────────────────
async def safe_send_cmd(payload: str):
    """Invia un messaggio testuale al WebSocket cmd con gestione errori."""
    if robot.cmd_ws:
        try:
            await robot.cmd_ws.send_text(payload)
            return True
        except Exception as e:
            log.warning("[CMD] Invio fallito: %s", e)
            # robot.cmd_ws = None
    return False
            
def _format_skill_data_for_llm(skill_results: dict) -> str:
    """Usa il formatter di ogni skill"""
    parts = []
    for skill_name, result in skill_results.items():
        parts.append(format_skill_result(skill_name, result))
    return "\n".join(parts)            

# def format_skill_response(speech: str, skill_results: dict) -> str:
    # """
    # Formatta la risposta speech includendo i dati delle skill eseguite.
    # L'LLM genera uno speech template che può contenere placeholder come:
    # - {datetime}, {date}, {time} per get_current_datetime
    # - {temperature}, {weather}, {description} per get_weather
    # - {news} per get_news
    # - {search_results} per web_search
    # """
    # if not skill_results:
        # return speech
    
    # format_data = {}
    
    # for skill_name, result in skill_results.items():
        # if not result.get("success", False):
            # continue
            
        # data = result.get("data", {})
        
        # if skill_name == "get_current_datetime":
            # format_data["datetime"] = data.get("datetime", "")
            # format_data["date"] = data.get("date", "")
            # format_data["time"] = data.get("time", "")
            # format_data["day_of_week"] = data.get("day_of_week", "")
            
        # elif skill_name == "get_weather":
            # format_data["temperature"] = f"{data.get('temperature', 0)}°C"
            # format_data["description"] = data.get("description", "")
            # format_data["weather"] = f"{format_data['description']}, {format_data['temperature']}"
            # format_data["windspeed"] = f"{data.get('windspeed', 0)} km/h"
            
        # elif skill_name == "get_news":
            # news_list = data.get("news", [])
            # if news_list:
                # news_text = "\n".join(
                    # f"  • {n.get('title', '?')}"
                    # for n in news_list
                # )
                # parts.append(f"- Notizie ({data.get('source', 'fonte sconosciuta')}):\n{news_text}")
            # else:
                # parts.append("- Notizie: nessuna trovata")
                
        # elif skill_name == "web_search":
            # results = data.get("results", [])
            # if results:
                # search_text = "\n".join(
                    # f"  • {r.get('title', '?')}"
                    # for r in results
                # )
                # parts.append(f"- Ricerca web (query: {data.get('query', '?')}):\n{search_text}")
            # else:
                # parts.append("- Ricerca web: nessun risultato")
    
    # # Sostituisci i placeholder nello speech
    # try:
        # formatted = speech.format(**format_data)
        # log.info("[SkillResponse] Speech formattato: %s", formatted)
        # return formatted
    # except KeyError as e:
        # log.warning("[SkillResponse] Placeholder mancante: %s, uso speech originale", e)
        # return speech


# ─── PIPELINE PRINCIPALE ─────────────────────────────────────────────────────
async def speak_startup_greeting():
    """Genera e pronuncia un saluto spontaneo una volta per avvio dell'ESP32."""
    if not robot.cmd_ws or not robot.audio_ws:
        log.info("[Avvio] Saluto rimandato: WebSocket non pronti.")
        return

    prompt = (
        "È appena iniziata una nuova accensione. Inventa un saluto breve, caldo e "
        "spontaneo rivolto ad Andrea, in italiano, che apra la giornata con una "
        "domanda su cosa fare insieme. Varia formulazione e tono: non usare sempre "
        "la stessa frase. Lasciati ispirare dal mio carattere in soul.md e dagli "
        "eventuali ricordi in memory.md, citando un ricordo solo se è davvero "
        "presente e pertinente. Non inventare esperienze o dettagli personali. "
        "Rispondi con il normale JSON richiesto dal sistema, senza comandi hardware; "
        "includi una sola frase nel campo speech e un'emozione valida."
    )
    result = await process_with_llm(prompt, temperature=0.9, allow_tools=False)
    speech = result.get("speech", "") if isinstance(result, dict) else ""
    if not isinstance(speech, str) or not speech.strip() or speech.startswith("Errore nella comunicazione"):
        speech = "Ciao Andrea! Eccomi, che cosa facciamo oggi?"
    speech = speech.strip()
    emotion = result.get("emotion", "happy") if isinstance(result, dict) else "happy"
    if emotion not in VALID_EMOTIONS:
        emotion = "happy"

    log.info("[Avvio] Saluto: %s", speech)
    await set_robot_state("speaking")
    robot.startup_greeting = {
        "id": datetime.now().isoformat(),
        "text": speech,
        "emotion": emotion,
    }
    robot.log_event("startup_greeting", robot.startup_greeting)
    try:
        await synthesize_and_send(speech, emotion)
    finally:
        await set_robot_state("idle")


async def _core_pipeline(text: str):
    """Logica centralizzata per l'elaborazione del testo: LLM → Comandi/Skill → TTS/Musica."""
    
    # ── LLM (prima richiesta) ───────────────────────────────────────────────
    robot.log_event("llm_start", {"input": text})
    recent_events = robot.consume_profile_events()
    pending_question = (robot.pending_memory_question
                        if time.monotonic() - robot.pending_memory_at <= 300 else "")
    robot.pending_memory_question = ""
    if pending_question:
        result = await process_with_llm(text, recent_events, conversation_history=robot.recent_dialogue(),
                                        pending_memory_question=pending_question)
    else:
        result = await process_with_llm(text, recent_events, conversation_history=robot.recent_dialogue())
    native_history = result.pop("_native_history", None)
    robot.log_event("llm_result", {"result": result})

    # ── SEPARAZIONE COMANDI E SKILL ─────────────────────────────────────────
    commands = result.get("commands", [])
    speech = result.get("speech", "")
    emotion  = result.get("emotion", "neutral")
    display_cmd = result.get("display", None)
    
    skill_results = {}
    skill_outputs = []
    skill_commands = []
    hardware_commands = []

    for cmd_obj in commands:
        if cmd_obj.get("cmd") == "use_skill":
            skill_commands.append(cmd_obj)
        else:
            hardware_commands.append(cmd_obj)
    
    # =========================================================================
    # Riproduci subito lo speech di attesa se ci sono skill
    # =========================================================================
    if skill_commands and speech:
        speech = defer_memory_claim(speech)
        log.info("[Core Pipeline] Riproduzione speech di attesa: '%s'", speech)
        robot.log_event("dialogue_response", {"text": speech, "emotion": emotion, "intermediate": True})
        await set_robot_state("speaking")
        await synthesize_and_send(speech, emotion)
        await set_robot_state("processing") # Torna in stato processing per l'attesa
        speech = "" # Svuota la variabile per fare spazio alla risposta finale
    # =========================================================================
    
    
    # ── ESECUZIONE SKILL E SECONDO PASSAGGIO LLM ────────────────────────────
    music_pcm = None
    music_title = None
    
    if skill_commands:        
        for cmd_obj in skill_commands:
            skill_name = cmd_obj.get("params", {}).get("skill")
            if skill_name:
                log.info("[Core Pipeline] Esecuzione skill: %s", skill_name)
                skill_result = await execute_command(cmd_obj)
                skill_results[skill_name] = skill_result
        
                # Controlla se la skill ha prodotto audio da riprodurre 
                if (skill_result and 
                    skill_result.get("success") and
                    skill_result.get("data", {}).get("_pcm_data")):
                    music_pcm = skill_result["data"].pop("_pcm_data")
                    music_title = skill_result["data"].get("title", "Musica")
                skill_outputs.append((skill_name, skill_result))

        # ── SECONDO PASSAGGIO LLM con i dati delle skill ──
        if skill_results:
            skill_data_summary = _format_skill_data_for_llm(skill_results)
            log.info("[Core Pipeline] Re-prompt LLM con dati skill: %s", skill_data_summary[:200])

            followup_prompt = (
                f"L'utente ha chiesto: \"{text}\"\n\n"
                f"Ho eseguito le skill e ottenuto questi dati:\n{skill_data_summary}\n\n"
                f"Ora rispondi all'utente usando questi dati reali. "
                f"NON usare use_skill, i dati li hai già. "
                f"Rispondi con il solito formato JSON."
            )

            if (native_history and len(commands) == 1 and len(skill_outputs) == 1
                    and skill_outputs[0][0] == "get_days_until"
                    and skill_outputs[0][1] and skill_outputs[0][1].get("success")):
                result2 = {"speech": calendar_speech(skill_outputs[0][1]["data"]), "emotion": "neutral"}
            elif native_history:
                robot.log_event("llm_followup_start", {"native": True})
                result2 = await finish_native_tools(native_history, commands, skill_outputs)
            else:
                robot.log_event("llm_followup_start", {"input": followup_prompt})
                result2 = await process_with_llm(followup_prompt, allow_tools=False)
            robot.log_event("llm_followup_result", {"result": result2})

            # Aggiorna speech, emotion, display dal secondo passaggio
            speech = result2.get("speech", speech)
            emotion = result2.get("emotion", emotion)
            display_cmd = result2.get("display", display_cmd)

            # Aggiungi eventuali comandi hardware dal secondo passaggio
            for cmd_obj in result2.get("commands", []):
                if cmd_obj.get("cmd") != "use_skill":
                    hardware_commands.append(cmd_obj)

    # Salva solo i metadati strutturati proposti dal modello. Le note delle skill
    # sono incluse nel secondo passaggio LLM, quindi possono contribuire alla memoria.
    proposals = [result, result2] if skill_results else [result]
    rejected_memory = False
    for proposal in proposals:
        if not isinstance(proposal, dict):
            continue
        updates = proposal.get("memory_updates")
        if isinstance(updates, list):
            grounded = grounded_memory_updates(updates, text, recent_events)
            rejected_memory |= len(grounded) < len(updates)
            proposal["memory_updates"] = grounded
    contextual_answer = contextual_memory_answer(pending_question, text) if (
        rejected_memory or is_date_answer(text)
        or any(isinstance(p, dict) and p.get("memory_updates") for p in proposals)
    ) else None
    if contextual_answer:
        # A reply to a clarification carries its meaning in the preceding question.
        for proposal in proposals:
            if isinstance(proposal, dict) and isinstance(proposal.get("memory_updates"), list):
                proposal["memory_updates"] = [item for item in proposal["memory_updates"]
                                              if item.strip().rstrip(".!").casefold() != text.strip().rstrip(".!").casefold()]
        result.setdefault("memory_updates", []).append(contextual_answer)
    profile_updates = apply_profile_updates(proposals)
    if contextual_answer and contextual_answer in profile_updates["memory_added"]:
        speech = ""
    if rejected_memory and not speech and not profile_updates["memory_added"]:
        speech = "Non ho ricevuto un dato completo da salvare. Puoi indicarmelo?"
    if rejected_memory and not profile_updates["memory_added"] and "?" in text:
        robot.pending_memory_question = text
        robot.pending_memory_at = time.monotonic()
    speech = finalize_memory_speech(speech, profile_updates["memory_added"])
    if profile_updates["memory_added"]:
        robot.log_event("memory_updated", {"count": len(profile_updates["memory_added"])})
        log.info("[Profilo] Aggiunti %d ricordi a memory.md", len(profile_updates["memory_added"]))
    if profile_updates["soul_changed"]:
        reason = profile_updates["soul_reason"]
        robot.log_event("soul_updated", {"file": "soul.md", "reason": reason})
        notice = f"Ti segnalo che ho aggiornato soul.md: {reason}."
        speech = f"{speech.rstrip()} {notice}".strip() if speech else notice
    
    # Valida emozione
    if emotion not in VALID_EMOTIONS:
        log.warning("[Core Pipeline] Emozione '%s' non valida, uso 'neutral'", emotion)
        emotion = "neutral"

    # La dashboard mostra il testo finale, incluso l'eventuale secondo passaggio.
    if speech:
        robot.log_event("dialogue_response", {"text": speech, "emotion": emotion})
        if LLM_PROVIDER == "ollama":
            robot.remember_dialogue(text, speech)
    

    log.info("[Core Pipeline] emotion=%s, hw_commands=%d, skills=%d, display=%s, speech=%s, music=%s",
             emotion, len(hardware_commands), len(skill_results), bool(display_cmd), bool(speech), bool(music_pcm))
    
    # ── COMANDI HARDWARE + DISPLAY + TTS in parallelo ─────────────────────────
    tasks = []

    if hardware_commands:
        tasks.append(execute_commands_parallel(hardware_commands))
        
    # Comando display opzionale da LLM
    if display_cmd and isinstance(display_cmd, dict):
        display_cmd_name = display_cmd.get("cmd", "")
        display_params = display_cmd.get("params", {})
        if display_cmd_name:
            tasks.append(execute_command({
                "cmd": display_cmd_name,
                "params": display_params
            }))

    # TTS con emozione
    if speech and robot.cmd_ws:
        await set_robot_state("speaking")
        robot.log_event("tts_start", {"text": speech, "emotion": emotion})
        tasks.append(synthesize_and_send(speech, emotion))

    if tasks:
        await asyncio.gather(*tasks)

    if speech:
        robot.log_event("tts_end", {})
        
    # Dopo il TTS (speech), riproduci la musica
    if music_pcm:
        log.info("[Core Pipeline] Avvio riproduzione musica: '%s' (%d bytes)", music_title, len(music_pcm))
        await send_music_to_esp32(music_pcm, music_title)
        
    # Imposta stato idle SOLO dopo che il TTS e l'eventuale musica sono completati
    await set_robot_state("idle")


async def run_pipeline(audio_bytes: bytes):
    """Esegue STT → passa il testo alla pipeline core."""
    if len(audio_bytes) < SAMPLE_RATE * 2 * 0.3:  # meno di 300ms
        log.warning("[Pipeline] Audio troppo corto, skip.")
        await set_robot_state("idle")
        return

    await set_robot_state("processing")
    robot.log_event("pipeline_start", {"audio_bytes": len(audio_bytes)})

    # ── STT ──────────────────────────────────────────────────────────────────
    robot.log_event("stt_start", {})
    transcript = await asyncio.to_thread(transcribe_audio, audio_bytes)
    robot.log_event("stt_result", {"text": transcript})

    if not transcript:
        log.warning("[Pipeline] Trascrizione vuota.")
        await set_robot_state("idle")
        return

    # Chiama la logica centralizzata
    await _core_pipeline(transcript)


async def run_pipeline_from_text(text: str):
    """Pipeline senza STT — usato dalla dashboard."""
    await set_robot_state("processing")
    robot.log_event("text_input", {"text": text})

    # Chiama la logica centralizzata
    await _core_pipeline(text)
   

# ─── SAFE WRAPPERS ───────────────────────────────────────────────────
async def safe_run_pipeline(audio_bytes: bytes):
    """Wrapper con gestione errori — il robot non resta mai bloccato."""
    try:
        await run_pipeline(audio_bytes)
    except Exception as e:
        log.error("[Pipeline] ERRORE: %s", repr(e), exc_info=True)
        await set_robot_state("idle")


async def safe_run_pipeline_from_text(text: str):
    """Wrapper con gestione errori per pipeline da testo."""
    try:
        await run_pipeline_from_text(text)
    except Exception as e:
        log.error("[Pipeline Text] ERRORE: %s", repr(e), exc_info=True)
        await set_robot_state("idle")


async def notify_timer_finished(seconds: int):
    """Annuncia la scadenza del timer quando il robot è disponibile."""
    robot.log_event("timer_finished", {"seconds": seconds})
    if not robot.cmd_ws:
        log.warning("[Timer] Scaduto dopo %d secondi, ma ESP32 non connesso", seconds)
        return

    # Evita di interrompere una risposta o una procedura già in corso.
    while robot.current_state != "idle" and robot.cmd_ws:
        await asyncio.sleep(0.25)
    if not robot.cmd_ws:
        return

    await set_robot_state("speaking")
    try:
        await synthesize_and_send(f"È scaduto il timer di {seconds} secondi.", "neutral")
    finally:
        await set_robot_state("idle")


# ─── CLASSIFICAZIONE COMANDI ─────────────────────────────────────────────────

COMMAND_CATEGORIES = {
    "motor": {"move_forward", "move_backward", "turn_left", "turn_right", "stop", "explore_control"},
    "led": {"set_led", "set_led_off", "set_led_rainbow", "set_led_auto", "set_led_zone",
            "set_led_frame", "set_led_brightness", "set_led_effect", "set_led_pattern"},
    "display": {"display_expression", "display_look", "display_text", 
                "display_progress", "display_icon", "display_split", "display_eyes"},
    "ultrasonic": {"us_get_distance", "us_set_mode", "us_scan", "us_stop_scan",
               "us_stop_follow", "us_follow_config", "us_get_scan_data",
               "us_calibrate_yaw"},
    "servo": {"set_servo", "servo_sweep"},       # futuro
    "sound": {"play_tone", "play_melody"},        # futuro
}

def classify_command(cmd: str) -> str:
    for category, cmds in COMMAND_CATEGORIES.items():
        if cmd in cmds:
            return category
    return "system"




# ─── KEYWORDS DI STOP MUSICA ─────────────────────────────────────────────────
MUSIC_STOP_KEYWORDS = {
    "stop", "basta", "ferma", "fermati", "smetti",
    "silenzio", "zitto", "spegni", "fine", "basta musica",
    "ferma la musica", "stop musica"
}


async def _check_music_stop_command(audio_bytes: bytes):
    """STT rapido per rilevare comandi di stop durante la musica."""
    try:
        transcript = await asyncio.to_thread(transcribe_audio, audio_bytes)
        transcript_lower = transcript.lower().strip()

        log.info("[MusicStop] Trascritto durante musica: '%s'", transcript)

        # Controlla se contiene una keyword di stop
        is_stop = any(kw in transcript_lower for kw in MUSIC_STOP_KEYWORDS)

        if is_stop:
            log.info("[MusicStop] Comando STOP rilevato!")
            music_abort_event.set()

            # Rispondi brevemente
            await asyncio.sleep(0.5)  # Aspetta che la musica si fermi
            await set_robot_state("speaking")
            await synthesize_and_send("Ok, fermo la musica!", "neutral")
            await set_robot_state("idle")
        else:
            log.debug("[MusicStop] Non è un comando stop, ignoro: '%s'", transcript)

    except Exception as e:
        log.error("[MusicStop] Errore: %s", repr(e))


# ─── ESECUZIONE COMANDI ──────────────────────────────────────────────────────

motor_abort_event = asyncio.Event() # Event per abort motori (bumper)
music_abort_event = asyncio.Event() # Event per abort musica



async def execute_command(cmd_obj: dict):
    """Valida ed invia un comando JSON all'ESP32."""
    cmd    = cmd_obj.get("cmd")
    params = cmd_obj.get("params", {})

    # Skill esterne (non vengono inviate all'ESP32, gestite dal server)
    if cmd == "use_skill":
        skill_name = params.get("skill")
        if not skill_name:
            log.warning("[SKILL] Nome skill mancante")
            return {"success": False, "error": "Skill name missing"}
        
        # Estrai parametri della skill (rimuovendo "skill" dal dict)
        skill_params = {k: v for k, v in params.items() if k != "skill"}

        if skill_name == "set_timer":
            skill_params["on_complete"] = notify_timer_finished
        
        if skill_name == "get_sensor_data":
            skill_params["sensor_data"] = robot.last_sensor_data
            skill_params["ultrasonic_data"] = {
                "distance_cm": robot.us_distance,
                "obstacle": robot.us_obstacle,
                "mode": robot.us_mode,
                "yaw": robot.us_yaw,
            }
        
        # Aggiorna yaw per la dashboard
        # if "yaw" in data:
            # robot.us_yaw = data["yaw"]
        
        log.info("[SKILL] Esecuzione: %s con params: %s", skill_name, skill_params)
        result = await execute_skill(skill_name, **skill_params)
        return result
    
    allowed = {
        "set_led", "set_led_off", "set_led_rainbow", "set_led_auto", "set_led_zone",
        "set_led_frame", "set_led_brightness", "set_led_effect", "set_led_pattern",
        "move_forward", "move_backward",
        "turn_left", "turn_right", "stop", "explore_control",
        "display_expression", "display_look", "display_text",
        "display_progress", "display_icon", "display_split", "display_eyes",
        "us_get_distance", "us_set_mode", "us_scan", "us_stop_scan",
        "us_stop_follow", "us_follow_config", "us_get_scan_data",
        "us_calibrate_yaw"
    }
    if cmd not in allowed:
        log.warning("[CMD] Comando non permesso: %s", cmd)
        return

    # Validazione parametri LED
    if cmd == "set_led":
        for ch in ("r", "g", "b"):
            v = params.get(ch, 0)
            params[ch] = max(0, min(255, int(v)))
        # Validazione indice LED singolo (opzionale)
        if "led" in params:
            led_idx = int(params["led"])
            if 0 <= led_idx < 20:
                params["led"] = led_idx
            else:
                log.warning("[CMD] Indice LED %d fuori range, rimosso.", led_idx)
                del params["led"]  # fallback: tutti i LED
        # Aggiorna stato solo se è "tutti i LED"
        if "led" not in params:
            robot.led_color = {"r": params["r"], "g": params["g"], "b": params["b"]}
        
        

    if cmd == "set_led_off":
        robot.led_color = {"r": 0, "g": 0, "b": 0}

    if cmd == "explore_control":
        if params.get("action") not in {"start", "pause", "resume", "stop"}:
            return
        params = {"action": params["action"]}

    # Validazione parametri motori
    if cmd in ("move_forward", "move_backward", "turn_left", "turn_right"):
        speed = params.get("speed", 150)
        params["speed"] = max(0, min(255, int(speed)))
        duration = params.get("duration_ms", 2000)
        params["duration_ms"] = max(0, min(10000, int(duration)))
        
              
    # Validazione parametri display
    if cmd == "display_text":
        for key in ("line1", "line2", "line3", "line4"):
            if key in params:
                params[key] = str(params[key])[:31]  # max 31 char (buffer ESP32)
        params["size"] = max(1, min(3, int(params.get("size", 1))))
        params["duration_ms"] = max(0, min(60000, int(params.get("duration_ms", 5000))))

    if cmd == "display_progress":
        params["percent"] = max(0, min(100, int(params.get("percent", 0))))
        if "label" in params:
            params["label"] = str(params["label"])[:23]
        params["duration_ms"] = max(0, min(60000, int(params.get("duration_ms", 0))))

    if cmd == "display_icon":
        params["icon_id"] = max(0, min(5, int(params.get("icon_id", 0))))
        if "text" in params:
            params["text"] = str(params["text"])[:31]
        params["duration_ms"] = max(0, min(60000, int(params.get("duration_ms", 3000))))

    if cmd == "display_split":
        for key in ("line1", "line2", "line3"):
            if key in params:
                params[key] = str(params[key])[:31]
        params["duration_ms"] = max(0, min(60000, int(params.get("duration_ms", 10000))))

    if cmd == "display_expression":
        exp = params.get("expression", "neutral")
        if exp not in VALID_EMOTIONS:
            log.warning("[CMD] Espressione '%s' non valida, uso 'neutral'", exp)
            params["expression"] = "neutral"

    if cmd == "display_look":
        valid_dirs = {"center", "left", "right", "up", "down"}
        d = params.get("direction", "center")
        if d not in valid_dirs:
            params["direction"] = "center"
    
    # Validazione parametri ultrasuoni
    if cmd == "us_set_mode":
        mode = params.get("mode", "monitor")
        if mode not in ("monitor", "follow", "scan"):
            log.warning("[CMD] Modalità US '%s' non valida, uso 'monitor'", mode)
            params["mode"] = "monitor"
        if mode == "follow":
            params["speed"] = max(160, min(255, int(params.get("speed", 200))))

    if cmd == "us_follow_config":
        params["speed"] = max(160, min(255, int(params.get("speed", 200))))
        if "target_cm" in params:
            params["target_cm"] = max(30, min(300, int(params["target_cm"])))
            


    payload = json.dumps({"cmd": cmd, "params": params})
    log.info("[CMD] → ESP32: %s", payload)

    sent = await safe_send_cmd(payload)
    robot.log_event("command_sent", {"cmd": cmd, "params": params, "sent": sent})
    
    
    
async def execute_commands_parallel(commands: list[dict]):
    """
    Raggruppa i comandi per categoria e li esegue:
      - Categorie diverse → in PARALLELO
      - Comandi nella stessa categoria → in SEQUENZA (rispettando duration_ms)
    
    Esempio LLM output:
      move_forward 500ms, turn_right 300ms, set_led rosso
    Risultato:
      - MOTOR: forward(500ms) → wait → right(300ms) → wait → stop
      - LED:   set_led rosso (istantaneo)
      - Entrambi partono INSIEME
    """
    if not commands:
        return

    # Raggruppa per categoria mantenendo l'ordine interno
    groups: dict[str, list[dict]] = {}
    for cmd_obj in commands:
        cat = classify_command(cmd_obj.get("cmd", ""))
        groups.setdefault(cat, []).append(cmd_obj)

    cats = ", ".join(f"{k}({len(v)})" for k, v in groups.items())
    log.info("[SEQ] %d comandi → categorie: %s", len(commands), cats)

    # Lancia ogni categoria in parallelo
    tasks = []

    if "motor" in groups:
        tasks.append(run_motor_sequence(groups["motor"]))

    if "led" in groups:
        tasks.append(run_led_sequence(groups["led"]))
        
    if "display" in groups:
        tasks.append(run_display_sequence(groups["display"]))
        
    if "ultrasonic" in groups:
        tasks.append(run_immediate_commands(groups["ultrasonic"]))

    if "system" in groups:
        tasks.append(run_immediate_commands(groups["system"]))

    await asyncio.gather(*tasks)
    log.info("[SEQ] Tutte le categorie completate.")


async def run_motor_sequence(commands: list[dict]):
    """
    Esegue comandi motore in sequenza, aspettando duration_ms tra uno e l'altro.
    Interrompibile da motor_abort_event (bumper).
    """
    motor_abort_event.clear()
    
    for i, cmd_obj in enumerate(commands):
        # Check abort
        if motor_abort_event.is_set():
            log.warning("[MOTOR] Sequenza abortita al passo %d/%d", i + 1, len(commands))
            await execute_command({"cmd": "stop", "params": {}})
            return

        cmd = cmd_obj.get("cmd", "")
        params = cmd_obj.get("params", {})
        duration_ms = params.get("duration_ms", 0)

        # Invia il comando
        await execute_command(cmd_obj)
        log.info("[MOTOR] %d/%d: %s (dur=%dms)", i + 1, len(commands), cmd, duration_ms)

        # Aspetta la durata, interrompibile da abort
        if duration_ms > 0 and cmd != "stop":
            aborted = await wait_or_abort(duration_ms)
            if aborted:
                log.warning("[MOTOR] Abort durante %s", cmd)
                await execute_command({"cmd": "stop", "params": {}})
                return

    # Fine sequenza: stop per sicurezza
    await execute_command({"cmd": "stop", "params": {}})
    log.info("[MOTOR] Sequenza completata.")


async def run_led_sequence(commands: list[dict]):
    """Esegue comandi LED in sequenza (di solito istantanei)."""
    for i, cmd_obj in enumerate(commands):
        await execute_command(cmd_obj)
        duration_ms = cmd_obj.get("params", {}).get("duration_ms", 0)
        if duration_ms > 0:
            await asyncio.sleep(duration_ms / 1000.0)
        else:
            await asyncio.sleep(0.02)


async def run_display_sequence(commands: list[dict]):
    """Esegue comandi display in sequenza con piccolo delay tra uno e l'altro."""
    for i, cmd_obj in enumerate(commands):
        await execute_command(cmd_obj)
        # Piccolo delay per dare tempo all'ESP32 di processare
        await asyncio.sleep(0.05)
    log.info("[DISPLAY] Sequenza %d comandi completata.", len(commands))


async def run_immediate_commands(commands: list[dict]):
    """Esegue comandi system immediatamente."""
    for cmd_obj in commands:
        await execute_command(cmd_obj)


async def wait_or_abort(duration_ms: int) -> bool:
    """
    Aspetta duration_ms millisecondi.
    Ritorna True se abortito (bumper), False se durata completata.
    """
    try:
        await asyncio.wait_for(
            motor_abort_event.wait(),
            timeout=duration_ms / 1000.0
        )
        return True   # abort triggerato
    except asyncio.TimeoutError:
        return False  # durata completata normalmente


# ─── GESTIONE STATO ──────────────────────────────────────────────────────────
async def set_robot_state(state: str):
    """Aggiorna stato e notifica ESP32 + dashboard."""
    robot.current_state = state

    # Notifica ESP32 solo per stati rilevanti
    if state in ("processing", "idle", "playing_music"):
        msg = json.dumps({"cmd": "state_update", "params": {"state": state}})
        for attempt in range(3):
            if await safe_send_cmd(msg):
                break
            await asyncio.sleep(0.1 * (attempt + 1))

    # Aggiorna espressione display in base allo stato
    if state == "processing":
        robot.current_emotion = "thinking"
        await safe_send_cmd(json.dumps({
            "cmd": "display_expression",
            "params": {"expression": "thinking"}
        }))
    elif state == "playing_music":
        robot.current_emotion = "happy"
        await safe_send_cmd(json.dumps({
            "cmd": "display_expression",
            "params": {"expression": "happy"}
        }))
    elif state == "idle":
        robot.current_emotion = "neutral"
        # Non forzare display_eyes qui — potrebbe esserci un display_text attivo con timeout

    robot.log_event("state_change", {"state": state})
    
    
    # ─── WEBSOCKET: AUDIO (ESP32 → Server) ───────────────────────────────────────
@app.websocket("/audio")
async def ws_audio(ws: WebSocket):
    await ws.accept()
    robot.audio_ws = ws
    robot.is_recording = False
    log.info("[WS Audio] ESP32 connesso.")
    robot.log_event("esp32_audio_connected", {})

    #Pulisci buffer con lock
    async with robot.audio_lock:
        robot.audio_buffer = []

    try:
        while True:
            msg = await ws.receive()

            # Controlla messaggio di disconnessione
            if msg.get("type") == "websocket.disconnect":
                break

            if "bytes" in msg:
                chunk = msg["bytes"]
                # Ignora audio se il robot sta parlando (evita eco/feedback)
                #if robot.current_state == "speaking":
                if robot.current_state in ["speaking", "processing"]:
                    log.debug("[WS Audio] Skip audio chunk: robot is speaking or processing")
                    continue
                    
                # ── VU-meter dashboard (max ~10 msg/s) ──
                now = time.time()
                if robot.dashboard_ws and now - robot.last_vu_broadcast >= 0.1:
                    robot.last_vu_broadcast = now
                    robot.log_event("audio_chunk", {"rms": pcm16_rms(chunk), "bytes": len(chunk)})
                
                # Durante musica: accumula per rilevare "stop"
                if robot.music_active:
                    async with robot.audio_lock:
                        robot.audio_buffer.append(msg["bytes"])
                        # Limita buffer a 3 secondi di audio durante musica
                        max_bytes = SAMPLE_RATE * 2 * 3  # 3 sec
                        total = sum(len(c) for c in robot.audio_buffer)
                        if total > max_bytes:
                            # Conserva la finestra più recente fino a 3 secondi;
                            # tagliare sempre a 10 chunk poteva perdere l'inizio
                            # della parola "stop" prima dell'end_of_speech.
                            while robot.audio_buffer and total > max_bytes:
                                total -= len(robot.audio_buffer.pop(0))
                    continue
                
                
                # Stato normale: accumula
                robot.is_recording = True
                async with robot.audio_lock:
                    robot.audio_buffer.append(chunk)

            elif "text" in msg:
                try:
                    data = json.loads(msg["text"])
                except json.JSONDecodeError:
                    log.warning("[WS Audio] JSON invalido ricevuto.")
                    continue

                if data.get("type") == "end_of_speech":
                    # Ignora end_of_speech se il robot sta parlando
                    if robot.current_state == "speaking":
                        log.debug("[WS Audio] Skip end_of_speech: robot is speaking")
                        continue
                        
                    log.info("[WS Audio] end_of_speech ricevuto. Buffer: %d byte, recording: %s",
                        sum(len(c) for c in robot.audio_buffer), robot.is_recording)
                        
                    # Durante musica: controlla se è un comando di stop
                    if robot.music_active:
                        async with robot.audio_lock:
                            if robot.audio_buffer:
                                audio_data = b"".join(robot.audio_buffer)
                                robot.audio_buffer = []
                            else:
                                audio_data = None

                        if audio_data and len(audio_data) > SAMPLE_RATE * 2 * 0.3:
                            # In modalità musica si usa lo STT solo per stop:
                            # non avviare mai la pipeline/LLM standard.
                            asyncio.create_task(
                                _check_music_stop_command(audio_data)
                            )
                        continue
                        
                    # Stato normale: pipeline completa
                    async with robot.audio_lock:
                        if robot.audio_buffer:
                            full_audio = b"".join(robot.audio_buffer)
                            robot.audio_buffer = []
                            robot.is_recording = False
                        else:
                            full_audio = None

                    if full_audio:
                        asyncio.create_task(safe_run_pipeline(full_audio))
                    else:
                        log.warning("[WS Audio] ⚠️ Buffer vuoto su end_of_speech — forzo idle")
                        await set_robot_state("idle")

    except WebSocketDisconnect:
        log.info("[WS Audio] ESP32 disconnesso (WebSocketDisconnect).")
    except RuntimeError as e:
        # FastAPI/Starlette a volte lancia RuntimeError invece di WebSocketDisconnect
        log.warning("[WS Audio] ESP32 disconnesso (RuntimeError): %s", e)
    except Exception as e:
        log.error("[WS Audio] Errore inatteso: %s", repr(e))
    finally:
        # Un socket vecchio non deve cancellare lo stato della connessione nuova.
        if robot.audio_ws is ws:
            robot.audio_ws = None
            async with robot.audio_lock:
                robot.audio_buffer = []
            robot.is_recording = False
            robot.log_event("esp32_audio_disconnected", {})


# ─── WEBSOCKET: COMANDI (Server ↔ ESP32) ─────────────────────────────────────
@app.websocket("/cmd")
async def ws_cmd(ws: WebSocket):
    await ws.accept()
    robot.cmd_ws = ws
    log.info("[WS Cmd] ESP32 connesso.")
    robot.log_event("esp32_cmd_connected", {})

    try:
        while True:
            msg = await ws.receive()

            #Controlla messaggio di disconnessione
            if msg.get("type") == "websocket.disconnect":
                break

            if "text" in msg:
                try:
                    data = json.loads(msg["text"])
                except json.JSONDecodeError:
                    log.warning("[WS Cmd] JSON invalido ricevuto.")
                    continue
                # Hello
                if data.get("type") == "hello":
                    log.info("[WS Cmd] Hello da ESP32: %s", data)

                elif data.get("event") == "robot_startup":
                    log.info("[Avvio] ESP32 pronto, preparo il saluto.")
                    if not robot.startup_greeting_started:
                        robot.startup_greeting_started = True
                        asyncio.create_task(speak_startup_greeting())

                elif data.get("event") == "diagnostic_report":
                    robot.last_diagnostic = data
                    robot.log_event("diagnostic_report", data)
                    
                # ACK comandi
                elif data.get("ack"):
                    ack_type = data["ack"]
                    if ack_type == "us_scan" and data.get("status") == "busy":
                        robot.us_scanning = True
                    log.info("[WS Cmd] ACK: %s", data)
                    robot.log_event("esp32_ack", data)

                    # Gli ACK aggiornano subito i LED; il successivo snapshot
                    # firmware riallinea l'intero stato.
                    if ack_type == "set_led" or ack_type == "set_led_off":
                        current_leds = robot.twin_state.get("leds") or [
                            {"r": 0, "g": 0, "b": 0} for _ in range(20)
                        ]
                        current_leds = [dict(led) for led in current_leds[:20]]
                        while len(current_leds) < 20:
                            current_leds.append({"r": 0, "g": 0, "b": 0})
                        if ack_type == "set_led_off":
                            current_leds = [{"r": 0, "g": 0, "b": 0} for _ in range(20)]
                        else:
                            color = {key: int(data.get(key, 0)) for key in ("r", "g", "b")}
                            index = data.get("led")
                            if isinstance(index, int) and 0 <= index < 20:
                                current_leds[index] = color
                            else:
                                current_leds = [dict(color) for _ in range(20)]
                        robot.twin_state["leds"] = current_leds
                        robot.twin_state_updated_at = time.time()
                        if all(led == current_leds[0] for led in current_leds):
                            robot.led_color = dict(current_leds[0])
                        robot.log_event("led_state", {"leds": current_leds})
                    
                    # ── ACK ultrasuoni che richiedono risposta vocale ──
                    if ack_type == "us_get_distance":
                        dist = data.get("distance_cm", -1)
                        obstacle = data.get("obstacle", False)
                        
                        if dist < 0:
                            response_text = "Non rilevo nessun ostacolo davanti a me, la via è libera."
                        elif obstacle:
                            response_text = f"Attenzione! C'è un ostacolo molto vicino, a soli {dist:.0f} centimetri."
                        elif dist < 50:
                            response_text = f"C'è qualcosa a {dist:.0f} centimetri davanti a me, abbastanza vicino."
                        elif dist < 150:
                            response_text = f"Rilevo un ostacolo a circa {dist:.0f} centimetri."
                        else:
                            response_text = f"L'ostacolo più vicino è a {dist:.0f} centimetri, abbastanza lontano."
                        
                        # Rispondi vocalmente
                        if robot.current_state in ("processing", "idle"):
                            await set_robot_state("speaking")
                            await synthesize_and_send(response_text, "neutral")
                            await set_robot_state("idle")
                    
                elif data.get("event") == "robot_state":
                    snapshot = {key: value for key, value in data.items() if key != "event"}
                    snapshot["updated_at"] = datetime.now().isoformat()
                    robot.twin_state = snapshot
                    robot.twin_state_updated_at = time.time()
                    state = snapshot.get("state")
                    if state and state != robot.current_state:
                        robot.current_state = state
                        robot.log_event("state_change", {"state": state})
                    display = snapshot.get("display") or {}
                    robot.display_mode = display.get("mode", robot.display_mode)
                    robot.current_emotion = display.get("expression", robot.current_emotion)
                    leds = snapshot.get("leds") or []
                    if len(leds) == 20 and all(led == leds[0] for led in leds):
                        robot.led_color = dict(leds[0])
                    robot.log_event("robot_state", snapshot)

                # Eventi bumper
                elif data.get("event") == "bumper_hit":
                    side = data.get("side", "unknown")
                    log.warning("[BUMPER] Collisione lato: %s", side)
                    robot.log_event("bumper_hit", {"side": side})
                    
                    motor_abort_event.set()
                    
                    # Lancia pipeline LLM con contesto bumper — non bloccare il loop WS
                    
                    # Se sta suonando musica, fermala anche
                    if robot.current_state == "playing_music":
                        music_abort_event.set()
                    
                    asyncio.create_task(
                        safe_run_pipeline_from_text(
                        f"[EVENTO AUTOMATICO] Monty ha appena colpito un ostacolo con il bumper {side}. "
                        f"Ha già fatto retromarcia e si è allontanato. "
                        f"Commenta brevemente la situazione in modo spontaneo e un po' ironico."
                        )
                    )


                # Eventi motore
                elif data.get("event") == "motor_timeout":
                    log.info("[MOT] Timeout motore raggiunto.")
                    robot.log_event("motor_timeout", {})
                    
                    
                    
                # ── Eventi sensori IMU ────────────────────────────────────────
                elif data.get("event") == "sensor_data":
                    # Dati periodici — broadcast alla dashboard, no reazione LLM
                    robot.last_sensor_data = data  # salva per consultazione
                    if "yaw" in data:
                        robot.us_yaw = data["yaw"]
                    robot.last_sensor_received_at = time.time()
                    now = time.time()
                    if now - robot.last_sensor_broadcast >= 0.5:
                        robot.last_sensor_broadcast = now
                        robot.log_event("sensor_data", {
                            "temp": data.get("temp"),
                            "press": data.get("press"),
                            "accel": data.get("accel"),
                            "gyro": data.get("gyro"),
                            "tilt": data.get("tilt"),
                            "state": data.get("state"),
                            "yaw": data.get("yaw"),
                            "floor": data.get("floor"),
                        })

                elif data.get("event") == "tap_detected":
                    intensity = data.get("intensity", 0)
                    log.warning("[SENSOR] 🤜 TAP rilevato! Intensità: %.2fg", intensity)
                    robot.log_event("tap_detected", {"intensity": intensity})

                    # Reazione LLM solo se il robot è IDLE (non interrompere conversazioni)
                    if robot.current_state == "idle":
                        # Intensità diversa → reazione diversa
                        if intensity > 1:
                            prompt = (
                                f"[EVENTO FISICO] Ti hanno dato un colpo molto forte (intensità: {intensity:.1f}g)! "
                                f"Reagisci in modo arrabbiatissimo."
                            )
                        elif intensity > 0.5:
                            prompt = (
                                f"[EVENTO FISICO] Ti hanno dato un colpetto medio (intensità: {intensity:.1f}g). "
                                f"Reagisci in modo un po' infastidito. "
                            )
                        else:
                            prompt = (
                                f"[EVENTO FISICO] TI hanno toccato leggermente (intensità: {intensity:.1f}g). "
                                f"Reagisci in modo curioso o divertito."
                            )
                        asyncio.create_task(safe_run_pipeline_from_text(prompt))

                elif data.get("event") == "tilt_alert":
                    angle_x = data.get("angle_x", 0)
                    angle_y = data.get("angle_y", 0)
                    log.warning("[SENSOR] ⚠️ TILT! X=%.1f° Y=%.1f°", angle_x, angle_y)
                    robot.log_event("tilt_alert", {"angle_x": angle_x, "angle_y": angle_y})

                    if robot.current_state in ("idle", "speaking"):
                        asyncio.create_task(safe_run_pipeline_from_text(
                            f"[EVENTO FISICO] Ti stai inclinando troppo! Angolo X={angle_x:.0f}°, Y={angle_y:.0f}°. "
                            f"Sei preoccupato di cadere. Reagisci con panico/preoccupazione. Max 1 frase breve."
                        ))

                elif data.get("event") == "tilt_recovered":
                    log.info("[SENSOR] ✓ Inclinazione recuperata")
                    robot.log_event("tilt_recovered", {})

                    if robot.current_state in ("idle", "speaking"):
                        asyncio.create_task(safe_run_pipeline_from_text(
                            "[EVENTO FISICO] Eri inclinato ma ora sei tornato dritto. "
                            "Esprimi sollievo in modo buffo. Max 1 frase brevissima."
                        ))

                elif data.get("event") == "freefall_detected":
                    log.critical("[SENSOR] 🆘 CADUTA LIBERA!")
                    robot.log_event("freefall_detected", {})

                    if robot.current_state in ("idle", "speaking"):
                        asyncio.create_task(safe_run_pipeline_from_text(
                            "[EVENTO CRITICO] Stai cadendo! Caduta libera rilevata! "
                            "Urla brevemente di paura. Max 3-4 parole."
                        ))
                # ── Eventi ultrasuoni ─────────────────────────────────────────
                elif data.get("event") == "explore_state":
                    robot.explore_state = {"phase": data.get("phase", "off"),
                                           "reason": data.get("reason", "unknown"),
                                           "target_yaw": data.get("target_yaw"),
                                           "clearance_cm": data.get("clearance_cm")}
                    robot.log_event("explore_state", robot.explore_state)

                elif data.get("event") == "us_data":
                    # Report periodico distanza (ogni 500ms dall'ESP32)
                    robot.us_distance = data.get("distance_cm", -1.0)
                    robot.us_raw_distance = data.get("raw_cm", -1.0)
                    robot.us_obstacle = data.get("obstacle", False)
                    robot.us_mode = data.get("mode", "monitor")
                    # I report periodici in coda possono precedere scan_started.
                    # Gli eventi finali chiudono la scansione.
                    robot.us_scanning = robot.us_scanning or data.get("scanning", False)
                    robot.us_follow_diagnostics = {
                        key: data.get(key) for key in
                        ("follow_status", "motors_running", "last_watchdog_stop",
                         "pwm_attached", "pwm_duty", "motor_command")
                    }
                    # I report ultrasonici periodici possono non includere lo yaw.
                    # In quel caso conserva l'ultimo valore ricevuto dai sensori.
                    if "yaw" in data:
                        robot.us_yaw = data["yaw"]
                    
                    # Broadcast alla dashboard (throttled a 500ms)
                    now = time.time()
                    if now - robot.last_us_broadcast >= 0.5:
                        robot.last_us_broadcast = now
                        us_payload = {
                            "distance_cm": robot.us_distance,
                            "raw_cm": robot.us_raw_distance,
                            "obstacle": robot.us_obstacle,
                            "mode": robot.us_mode,
                            "scanning": robot.us_scanning,
                            **robot.us_follow_diagnostics,
                        }
                        if "yaw" in data:
                            us_payload["yaw"] = robot.us_yaw
                        robot.log_event("us_data", us_payload)

                elif data.get("event") == "us_anticollision":
                    dist = data.get("distance_cm", 0)
                    log.warning("[US] ⚠️ Anticollisione! Distanza: %.1f cm", dist)
                    robot.log_event("us_anticollision", {"distance_cm": dist})
                    
                    # Abort sequenza motori in corso
                    motor_abort_event.set()
                    
                    # Reazione LLM (solo se idle, per non interrompere conversazioni)
                    if robot.current_state == "idle" and not robot.us_scanning:
                        asyncio.create_task(safe_run_pipeline_from_text(
                            f"[EVENTO AUTOMATICO] Il sensore ultrasuoni ha rilevato un ostacolo a {dist:.0f} cm "
                            f"e ti sei fermato automaticamente. Commenta brevemente."
                        ))

                elif data.get("event") == "move_blocked":
                    dist = data.get("distance_cm", 0)
                    reason = data.get("reason", "unknown")
                    log.warning("[US] Movimento bloccato: %s a %.1f cm", reason, dist)
                    robot.log_event("move_blocked", {"reason": reason, "distance_cm": dist})

                elif data.get("event") == "follow_target_lost":
                    log.info("[US] Follow-me: target perso")
                    robot.log_event("follow_target_lost", {})
                    
                    if robot.current_state == "idle":
                        asyncio.create_task(safe_run_pipeline_from_text(
                            "[EVENTO AUTOMATICO] Stavi seguendo qualcuno ma l'hai perso di vista. "
                            "Commenta brevemente con tono dispiaciuto."
                        ))

                elif data.get("event") == "scan_started":
                    log.info("[US] Scansione 360° avviata")
                    robot.us_scanning = True
                    robot.us_scan_data = []
                    robot.us_scan_progress = 0
                    robot.log_event("scan_started", {})

                elif data.get("event") == "scan_point":
                    # I punti sono telemetria e possono arrivare dopo l'evento finale.
                    if not robot.us_scanning:
                        continue
                    # Punto singolo della scansione (aggiornamento live)
                    step = data.get("step", 0)
                    angle = data.get("angle", 0)
                    distance = data.get("distance", -1)
                    
                    robot.us_scan_data.append({"a": angle, "d": distance})
                    robot.us_scan_progress = int((step + 1) * 100 / 36)
                    
                    # Broadcast live alla dashboard per rendering in tempo reale
                    robot.log_event("scan_point", {
                        "step": step,
                        "angle": angle,
                        "distance": distance,
                        "progress": robot.us_scan_progress,
                    })

                elif data.get("event") == "scan_complete":
                    points = data.get("points", 0)
                    scan_data = data.get("data", [])
                    log.info("[US] Scansione completata: %d punti", points)
                    
                    robot.us_scanning = False
                    robot.us_scan_data = scan_data
                    robot.us_scan_progress = 100
                    
                    robot.log_event("scan_complete", {
                        "points": points,
                        "data": scan_data,
                    })

                elif data.get("event") == "scan_stopped":
                    robot.us_scanning = False
                    robot.log_event("scan_stopped", {"reason": data.get("reason", "scan_interrupted")})

    except WebSocketDisconnect:
        log.info("[WS Cmd] ESP32 disconnesso (WebSocketDisconnect).")
    except RuntimeError as e:
        log.warning("[WS Cmd] ESP32 disconnesso (RuntimeError): %s", e)
    except Exception as e:
        log.error("[WS Cmd] Errore inatteso: %s", repr(e))
    finally:
        if robot.cmd_ws is ws:
            robot.cmd_ws = None
            robot.us_scanning = False
            robot.explore_state = {"phase": "off", "reason": "connection_lost"}
            robot.log_event("explore_state", robot.explore_state)
            robot.log_event("esp32_cmd_disconnected", {})


# ─── WEBSOCKET: DASHBOARD ────────────────────────────────────────────────────
@app.websocket("/dashboard")
async def ws_dashboard(ws: WebSocket):
    await ws.accept()
    robot.dashboard_ws.append(ws)
    log.info("[Dashboard] Connessa.")

    # Invia stato iniziale
    try:
        await ws.send_text(json.dumps({
            "type": "init",
            "startup_greeting": robot.startup_greeting,
            "state": robot.current_state,
            "led_color": robot.led_color,
            "robot_state": robot.twin_state,
            "robot_state_updated_at": (
                datetime.fromtimestamp(robot.twin_state_updated_at).isoformat()
                if robot.twin_state_updated_at else None
            ),
            "sensor_data": robot.last_sensor_data,
            "diagnostic": robot.last_diagnostic,
            "explore_state": robot.explore_state,
            "sensor_data_updated_at": (
                datetime.fromtimestamp(robot.last_sensor_received_at).isoformat()
                if robot.last_sensor_received_at else None
            ),
            "esp32_audio": robot.audio_ws is not None,
            "esp32_cmd":   robot.cmd_ws is not None,
             "ultrasonic": {
                **robot.us_follow_diagnostics,
                "distance_cm": robot.us_distance,
                "obstacle": robot.us_obstacle,
                "mode": robot.us_mode,
                "scanning": robot.us_scanning,
                "scan_progress": robot.us_scan_progress,
                "scan_data": robot.us_scan_data,
                "yaw": robot.us_yaw,
            },
        }))
    except Exception:
        pass

    try:
        while True:
            msg = await ws.receive()

            #Controlla disconnessione
            if msg.get("type") == "websocket.disconnect":
                break

            if "text" in msg:
                try:
                    data = json.loads(msg["text"])
                except json.JSONDecodeError:
                    continue

                # Dashboard può inviare comandi manuali
                if data.get("type") == "manual_command":
                    cmd_obj = data.get("cmd_obj", {})                 
                    await execute_command(cmd_obj)

                elif data.get("type") == "run_diagnostics":
                    sent = await safe_send_cmd(json.dumps({"cmd": "run_diagnostics", "params": {}}))
                    if not sent:
                        report = {
                            "event": "diagnostic_report", "ok": False,
                            "bmp280": False, "imu": False, "ultrasonic": False,
                            "microphone": False, "error": "ESP32 non connesso"
                        }
                        robot.last_diagnostic = report
                        robot.log_event("diagnostic_report", report)

                # Dashboard può inviare testo direttamente (bypass STT)
                elif data.get("type") == "text_input":
                    text = data.get("text", "")
                    if text:
                        asyncio.create_task(safe_run_pipeline_from_text(text))
                
                # ── Comandi ultrasuoni dalla dashboard ────────────────────────
                elif data.get("type") == "us_command":
                    us_cmd = data.get("command", "")
                    us_params = data.get("params", {})
                    
                    if us_cmd == "get_distance":
                        await execute_command({"cmd": "us_get_distance", "params": {}})
                    
                    elif us_cmd == "set_mode":
                        mode = us_params.get("mode", "monitor")
                        speed = us_params.get("speed", 200)
                        await execute_command({"cmd": "us_set_mode", "params": {"mode": mode, "speed": speed}})
                    
                    elif us_cmd == "scan":
                        await execute_command({"cmd": "us_scan", "params": {}})

                    elif us_cmd == "stop_scan":
                        await execute_command({"cmd": "us_stop_scan", "params": {}})
                    
                    elif us_cmd == "stop_follow":
                        await execute_command({"cmd": "us_stop_follow", "params": {}})
                    
                    elif us_cmd == "calibrate_yaw":
                        await execute_command({"cmd": "us_calibrate_yaw", "params": {}})
                    
                    elif us_cmd == "follow_config":
                        speed = us_params.get("speed", 200)
                        await execute_command({"cmd": "us_follow_config", "params": {"speed": speed}})

                # ── Richiesta dati scansione dalla dashboard ──────────────────
                elif data.get("type") == "us_get_scan_data":
                    # Invia i dati dell'ultima scansione direttamente dalla cache server
                    await ws.send_text(json.dumps({
                        "type": "scan_data",
                        "data": robot.us_scan_data,
                        "points": len(robot.us_scan_data),
                        "complete": not robot.us_scanning,
                        "progress": robot.us_scan_progress,
                    }))

    except WebSocketDisconnect:
        pass
    except RuntimeError:
        pass
    except Exception as e:
        log.error("[Dashboard] Errore: %s", repr(e))
    finally:
        if ws in robot.dashboard_ws:
            robot.dashboard_ws.remove(ws)
        log.info("[Dashboard] Disconnessa.")


audio_settings_lock = asyncio.Lock()


@app.get("/audio/settings")
async def get_audio_settings():
    runtime = audio_runtime
    return {
        "tts_voice": runtime.tts_voice, "stt_model": runtime.stt_model,
        "stt_language": runtime.stt_language,
        "tts_voices": sorted(available_tts_voices()),
        "stt_models": STT_MODELS, "stt_languages": STT_LANGUAGES,
    }


class VoicePreview(BaseModel):
    voice: str


@app.post("/audio/preview")
async def preview_audio_voice(settings: VoicePreview):
    try:
        pcm, rate = await asyncio.to_thread(
            render_piper_voice, "Ciao Andrea, questa è una prova della voce di Monty.", settings.voice
        )
    except ValueError as exc:
        raise HTTPException(status_code=503, detail=str(exc)) from exc
    output = io.BytesIO()
    with wave.open(output, "wb") as audio:
        audio.setnchannels(1)
        audio.setsampwidth(2)
        audio.setframerate(rate)
        audio.writeframes(pcm)
    return Response(content=output.getvalue(), media_type="audio/wav")


@app.put("/audio/settings")
async def update_audio_settings(settings: AudioSettings):
    global audio_runtime
    async with audio_settings_lock:
        if (settings.tts_voice not in available_tts_voices()
                or settings.stt_model not in STT_MODELS
                or settings.stt_language not in STT_LANGUAGES):
            raise HTTPException(status_code=422, detail="Configurazione audio non valida.")
        current = audio_runtime
        if settings.tts_voice != current.tts_voice:
            try:
                await asyncio.to_thread(render_piper_voice, "Prova.", settings.tts_voice)
            except ValueError as exc:
                raise HTTPException(status_code=503, detail=str(exc)) from exc
        next_whisper = current.whisper
        if settings.stt_model != current.stt_model:
            try:
                next_whisper = await asyncio.to_thread(
                    WhisperModel, settings.stt_model, device="cpu", compute_type="int8"
                )
            except Exception as exc:
                log.error("Caricamento Whisper fallito: %s", exc)
                raise HTTPException(status_code=503, detail="Impossibile caricare il modello STT.") from exc
        try:
            temporary_path = AUDIO_SETTINGS_PATH.with_suffix(".json.tmp")
            temporary_path.write_text(json.dumps({
                "tts_voice": settings.tts_voice, "stt_model": settings.stt_model,
                "stt_language": settings.stt_language,
            }), encoding="utf-8")
            temporary_path.replace(AUDIO_SETTINGS_PATH)
        except OSError as exc:
            raise HTTPException(status_code=500, detail="Impossibile salvare la configurazione audio.") from exc
        audio_runtime = AudioRuntime(
            settings.tts_voice, settings.stt_model, settings.stt_language, next_whisper
        )
        log.info("[Audio] Attivi: Piper=%s Whisper=%s lingua=%s",
                 audio_runtime.tts_voice, audio_runtime.stt_model, audio_runtime.stt_language)
    return await get_audio_settings()


def list_ollama_models():
    try:
        with urlopen(OLLAMA_HOST.rstrip("/") + "/api/tags", timeout=5) as response:
            data = json.load(response)
        if not isinstance(data["models"], list):
            raise ValueError("Elenco modelli non valido")
        return sorted({item["name"] for item in data["models"]
                       if isinstance(item, dict) and isinstance(item.get("name"), str)
                       and item["name"]})
    except (OSError, URLError, ValueError, KeyError, TypeError) as exc:
        log.warning("Impossibile leggere i modelli Ollama: %s", exc)
        raise HTTPException(status_code=503, detail="Ollama non è raggiungibile o ha restituito dati non validi.") from exc


@app.get("/llm/settings")
async def get_llm_settings():
    warning = None
    try:
        models = await asyncio.to_thread(list_ollama_models)
    except HTTPException:
        models = []
        warning = "Ollama non raggiungibile."
    return {"model": OLLAMA_MODEL, "models": models, "provider": LLM_PROVIDER,
            "openai_model": OPENAI_MODEL, "openai_configured": bool(openai_api_key()),
            "ollama_warning": warning}


@app.put("/llm/settings")
async def update_llm_settings(settings: LLMSettings):
    global OLLAMA_MODEL, LLM_PROVIDER, OPENAI_MODEL
    model = settings.model.strip()
    openai_model = settings.openai_model.strip()
    key = (settings.openai_key or "").strip()
    if settings.provider not in ("ollama", "openai") or not model or not openai_model:
        raise HTTPException(status_code=422, detail="Configurazione LLM non valida.")
    models = []
    if settings.provider == "ollama":
        models = await asyncio.to_thread(list_ollama_models)
        if model not in models:
            raise HTTPException(status_code=422, detail="Il modello selezionato non è presente su Ollama.")
    if settings.provider == "openai" and not (key or openai_api_key()):
        raise HTTPException(status_code=422, detail="Configura prima la chiave API OpenAI.")
    try:
        if key:
            key_tmp = OPENAI_KEY_PATH.with_suffix(".tmp")
            fd = os.open(key_tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            with os.fdopen(fd, "w", encoding="utf-8") as key_file:
                key_file.write(key)
            key_tmp.replace(OPENAI_KEY_PATH)
        temporary_path = LLM_SETTINGS_PATH.with_suffix(".json.tmp")
        temporary_path.write_text(json.dumps({"model": model, "provider": settings.provider,
                                             "openai_model": openai_model}, ensure_ascii=False), encoding="utf-8")
        temporary_path.replace(LLM_SETTINGS_PATH)
    except OSError as exc:
        log.error("Salvataggio configurazione LLM fallito: %s", exc)
        raise HTTPException(status_code=500, detail="Impossibile salvare la configurazione.") from exc
    OLLAMA_MODEL = model
    LLM_PROVIDER = settings.provider
    OPENAI_MODEL = openai_model
    return await get_llm_settings()


# ─── HTTP: STATUS ─────────────────────────────────────────────────────────────
@app.get("/status")
async def status():
    return {
        "state":         robot.current_state,
        "led_color":     robot.led_color,
        "robot_state":   robot.twin_state,
        "robot_state_updated_at": (
            datetime.fromtimestamp(robot.twin_state_updated_at).isoformat()
            if robot.twin_state_updated_at else None
        ),
        "emotion":       robot.current_emotion,
        "display_mode":  robot.display_mode,
        "esp32_audio":   robot.audio_ws is not None,
        "esp32_cmd":     robot.cmd_ws is not None,
        "dashboard_cnt": len(robot.dashboard_ws),
        "ultrasonic": {
            "distance_cm":  robot.us_distance,
            "obstacle":     robot.us_obstacle,
            "mode":         robot.us_mode,
            "scanning":     robot.us_scanning,
            "scan_progress": robot.us_scan_progress,
            "yaw":          robot.us_yaw,
        },
    }


# ─── ENTRY POINT ─────────────────────────────────────────────────────────────
if __name__ == "__main__":
    uvicorn.run(
        "server:app",
        host="0.0.0.0",
        port=8765,
        reload=True,
        log_level="info"
    )
