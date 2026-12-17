"""Skill: Cerca e riproduce musica da YouTube tramite speaker ESP32."""

import os
import sys
import asyncio
import subprocess
import logging
import shutil
import tempfile
import time
from typing import Any, Dict, Optional
from .base import BaseSkill

log = logging.getLogger("robot.skills.youtube")

# Cartella temporanea per audio scaricato
AUDIO_CACHE_DIR = os.path.join(os.path.dirname(__file__), "..", "audio_cache")
os.makedirs(AUDIO_CACHE_DIR, exist_ok=True)

# Durata massima riproduzione (secondi)
MAX_PLAY_SECONDS = 180
# Sample rate output (deve matchare quello dell'ESP32)
OUTPUT_SAMPLE_RATE = 22050


class YouTubeSkill(BaseSkill):
    name = "play_music"
    description = "Cerca una canzone su YouTube e la riproduce dall'altoparlante"
    params_schema = {
        "query": "titolo canzone o artista (obbligatorio)",
        "duration": "secondi da riprodurre, max 180 (default: 120)"
    }
    example = '{"cmd":"use_skill","params":{"skill":"play_music","query":"Bohemian Rhapsody Queen"}}'

    def format_result(self, data: Dict[str, Any]) -> str:
        if data.get("audio_ready"):
            return (
                f"Musica pronta: \"{data.get('title', '?')}\" "
                f"({data.get('duration', '?')}s)"
            )
        return f"Musica: errore"

    async def execute(
        self, query: str = "", duration: int = 30, **kwargs
    ) -> Dict[str, Any]:
        if not query:
            return {"success": False, "error": "Nessuna canzone specificata"}

        duration = max(5, min(MAX_PLAY_SECONDS, int(duration)))
        self._cleanup_stale_workdirs()
        work_dir = tempfile.mkdtemp(prefix="youtube_", dir=AUDIO_CACHE_DIR)

        try:
            # 1. Cerca su YouTube e scarica audio
            audio_path, title, download_error = await self._download_audio(
                query, duration, work_dir
            )

            if not audio_path or not os.path.exists(audio_path):
                return {
                    "success": False,
                    "error": download_error or "Impossibile scaricare l'audio",
                }

            # 2. Converti in PCM16 mono (stesso formato TTS)
            pcm_path = await self._convert_to_pcm(audio_path, duration, work_dir)

            if not pcm_path or not os.path.exists(pcm_path):
                return {"success": False, "error": "Errore conversione audio"}

            # Leggi i byte PCM
            with open(pcm_path, "rb") as f:
                pcm_bytes = f.read()

            # Cleanup file temporanei
            self._cleanup(audio_path, pcm_path)

            log.info("[YouTube] Pronto: '%s', %d bytes PCM (%.1fs)",
                     title, len(pcm_bytes), len(pcm_bytes) / (OUTPUT_SAMPLE_RATE * 2))

            return {
                "success": True,
                "data": {
                    "title": title,
                    "duration": duration,
                    "audio_bytes": len(pcm_bytes),
                    "audio_ready": True,
                    "_pcm_data": pcm_bytes
                }
            }

        except Exception as e:
            log.error("[YouTube] Errore: %s", repr(e))
            return {"success": False, "error": str(e)}
        finally:
            shutil.rmtree(work_dir, ignore_errors=True)

    async def _download_audio(
        self, query: str, max_duration: int, work_dir: str
    ) -> tuple[Optional[str], Optional[str], Optional[str]]:
        """Scarica audio da YouTube usando yt-dlp."""
        ytdlp = shutil.which("yt-dlp")
        if not ytdlp:
            return None, None, "yt-dlp non trovato nel PATH del server"

        # yt-dlp non abilita Node automaticamente. YouTube richiede il runtime
        # EJS per risolvere le challenge che proteggono i link ai media.
        # Il server può avere un PATH vecchio rispetto all'installazione di Node;
        # cerchiamo quindi anche PATH registrati da Windows e percorsi standard.
        js_runtime = self._find_js_runtime()
        if not js_runtime:
            return None, None, (
                "Runtime JavaScript non trovato dal server. Installa Node.js 22+ "
                "e riavvia il server; in alternativa imposta YTDLP_JS_RUNTIME "
                "al percorso completo di node.exe"
            )

        output_template = os.path.join(work_dir, "%(id)s.%(ext)s")
        js_args = ["--js-runtimes", f"node:{js_runtime}"]
        # Evita risultati tipo compilation/playlist molto lunghe: con il limite
        # di dimensione possono lasciare solo un .part e yt-dlp può terminare
        # senza produrre un file utilizzabile. Cerca più risultati e seleziona
        # il primo video di durata plausibile per un brano.
        search_url = f"ytsearch5:{query}"
        duration_filter = ["--match-filter", "duration <= 600"]

        # Step 1: Ottieni titolo (separato, più affidabile)
        title_cmd = [
            ytdlp,
            *js_args,
            search_url,
            "--print", "title",
            "--no-download",
            "--no-playlist",
            *duration_filter,
            "--quiet",
        ]

        # Step 2: Scarica audio
        download_cmd = [
            ytdlp,
            *js_args,
            search_url,
            "--format", "bestaudio/best",
            "--max-filesize", "32M",
            "--extract-audio",
            "--audio-format", "mp3",
            "--audio-quality", "9",
            "--no-playlist",
            *duration_filter,
            "--output", output_template,
            "--quiet",
            "--retries", "3",
            "--fragment-retries", "3",
        ]

        def run_title():
            return subprocess.run(
                title_cmd, capture_output=True, text=True, timeout=15
            )

        def run_download():
            return subprocess.run(
                download_cmd, capture_output=True, text=True, timeout=60
            )

        # Ottieni titolo
        title = "Brano sconosciuto"
        try:
            title_result = await asyncio.to_thread(run_title)
            if title_result.returncode == 0 and title_result.stdout.strip():
                title = title_result.stdout.strip().split("\n")[0]
                log.info("[YouTube] Titolo: '%s'", title)
        except Exception as e:
            log.warning("[YouTube] Titolo non ottenuto: %s", e)

        # Scarica
        result = await asyncio.to_thread(run_download)

        if result.returncode != 0:
            stderr = result.stderr[:500] if result.stderr else "nessun errore specifico"
            log.error("[YouTube] yt-dlp errore (code %d): %s",
                      result.returncode, stderr)
            return None, None, f"yt-dlp: {stderr}"

        # Cerca il file scaricato
        filepath = None
        for ext in (".mp3", ".m4a", ".webm", ".opus", ".ogg"):
            for f in os.listdir(work_dir):
                if f.endswith(ext):
                    filepath = os.path.join(work_dir, f)
                    break
            if filepath:
                break

        if not filepath:
            partial_files = [
                f for f in os.listdir(work_dir)
                if f.endswith(".part") or f.endswith(".ytdl")
            ]
            log.error("[YouTube] Nessun file audio in %s. Contenuto: %s",
                      work_dir, os.listdir(work_dir))
            if partial_files:
                return None, None, (
                    "yt-dlp ha lasciato un download incompleto "
                    f"({', '.join(partial_files[:2])}); risultato troppo grande "
                    "o download interrotto"
                )
            return None, None, "yt-dlp non ha prodotto un file audio"

        log.info("[YouTube] File: %s (%.1f KB)", filepath,
                 os.path.getsize(filepath) / 1024)
        return filepath, title, None

    @staticmethod
    def _find_js_runtime() -> Optional[str]:
        """Trova Node anche se il processo server ha un PATH Windows obsoleto."""
        candidates = []

        configured = os.environ.get("YTDLP_JS_RUNTIME")
        if configured:
            candidates.append(configured.strip().strip('"'))

        node_home = os.environ.get("NODE_HOME")
        if node_home:
            candidates.append(os.path.join(node_home, "node.exe"))

        on_path = shutil.which("node")
        if on_path:
            candidates.append(on_path)

        if sys.platform == "win32":
            # Node.js MSI and common per-user installs.
            program_files = os.environ.get("ProgramFiles", r"C:\Program Files")
            local_app_data = os.environ.get("LOCALAPPDATA", "")
            candidates.extend([
                os.path.join(program_files, "nodejs", "node.exe"),
                os.path.join(local_app_data, "Programs", "nodejs", "node.exe"),
            ])

            # Refresh PATH entries from the registry so a server started before
            # Node installation can still locate it without relying on Codex's PATH.
            try:
                import winreg

                for root, subkey in (
                    (winreg.HKEY_CURRENT_USER, r"Environment"),
                    (winreg.HKEY_LOCAL_MACHINE,
                     r"SYSTEM\CurrentControlSet\Control\Session Manager\Environment"),
                ):
                    try:
                        with winreg.OpenKey(root, subkey) as key:
                            value, _ = winreg.QueryValueEx(key, "PATH")
                            expanded_path = os.path.expandvars(value)
                            registry_node = shutil.which("node", path=expanded_path)
                            if registry_node:
                                candidates.append(registry_node)
                    except OSError:
                        continue
            except ImportError:
                pass

        seen = set()
        for candidate in candidates:
            if not candidate:
                continue
            candidate = os.path.abspath(os.path.expandvars(candidate))
            normalized = os.path.normcase(candidate)
            if normalized in seen:
                continue
            seen.add(normalized)
            if os.path.isfile(candidate):
                return candidate
        return None

    @staticmethod
    def _cleanup_stale_workdirs(max_age_seconds: int = 24 * 60 * 60) -> None:
        """Rimuove solo le cartelle temporanee della skill rimaste da crash vecchi."""
        cutoff = time.time() - max_age_seconds
        try:
            with os.scandir(AUDIO_CACHE_DIR) as entries:
                for entry in entries:
                    if not entry.name.startswith("youtube_"):
                        continue
                    try:
                        if (entry.is_dir(follow_symlinks=False)
                                and entry.stat(follow_symlinks=False).st_mtime < cutoff):
                            shutil.rmtree(entry.path, ignore_errors=True)
                    except OSError as e:
                        log.warning("[YouTube] Cleanup residuo fallito per %s: %s", entry.name, e)
        except OSError as e:
            log.warning("[YouTube] Impossibile controllare la cache temporanea: %s", e)

    async def _convert_to_pcm(
        self, input_path: str, max_seconds: int, work_dir: str
    ) -> str:
        """Converte audio in PCM16 mono, stesso formato del TTS ESP32."""

        output_path = os.path.join(work_dir, "playback.raw")

        cmd = [
            "ffmpeg",
            "-y",
            "-i", input_path,
            "-t", str(max_seconds),
            "-ar", str(OUTPUT_SAMPLE_RATE),
            "-ac", "1",
            "-f", "s16le",
            "-acodec", "pcm_s16le",
            output_path
        ]

        def run():
            return subprocess.run(
                cmd, capture_output=True, text=True, timeout=60
            )

        result = await asyncio.to_thread(run)

        if result.returncode != 0:
            log.error("[YouTube] ffmpeg errore: %s", result.stderr[:300])
            self._cleanup(input_path)
            return None

        file_size = os.path.getsize(output_path)
        log.info("[YouTube] PCM: %d bytes (%.1fs @ %dHz)",
                 file_size, file_size / (OUTPUT_SAMPLE_RATE * 2), OUTPUT_SAMPLE_RATE)
        return output_path

    def _cleanup(self, *paths):
        """Rimuovi file temporanei."""
        for path in paths:
            try:
                if path and os.path.exists(path):
                    os.remove(path)
                    log.debug("[YouTube] Cleanup: rimosso %s", path)
            except Exception as e:
                log.warning("[YouTube] Cleanup fallito per %s: %s", path, e)
