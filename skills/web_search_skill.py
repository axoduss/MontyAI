"""Skill: Ricerca web via DuckDuckGo."""

from html.parser import HTMLParser
from typing import Any, Dict
import httpx
import logging
from urllib.parse import parse_qs, unquote, urljoin, urlsplit
from .base import BaseSkill

log = logging.getLogger("robot.skills.search")


class _DDGResultParser(HTMLParser):
    """Estrae i link titolo dei risultati senza dipendere dalla loro formattazione interna."""

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.results = []
        self._href = None
        self._title_parts = []

    def handle_starttag(self, tag, attrs):
        if tag.lower() != "a" or self._href is not None:
            return
        attrs = dict(attrs)
        classes = attrs.get("class", "").split()
        if "result__a" in classes and attrs.get("href"):
            self._href = attrs["href"]
            self._title_parts = []

    def handle_data(self, data):
        if self._href is not None:
            self._title_parts.append(data)

    def handle_endtag(self, tag):
        if tag.lower() == "a" and self._href is not None:
            title = " ".join("".join(self._title_parts).split())
            self.results.append((self._href, title))
            self._href = None
            self._title_parts = []


class WebSearchSkill(BaseSkill):
    name = "web_search"
    description = "Ricerca su internet"
    params_schema = {
        "query": "termini di ricerca (obbligatorio)",
        "limit": "numero risultati (default: 3)"
    }
    example = '{"cmd":"use_skill","params":{"skill":"web_search","query":"capitale Italia"}}'

    def format_result(self, data: Dict[str, Any]) -> str:
        results = data.get("results", [])
        if not results:
            return "Ricerca web: nessun risultato"
        search_text = "\n".join(
            f"  • {r.get('title', '?')}" for r in results
        )
        return f"Ricerca web (query: {data.get('query', '?')}):\n{search_text}"

    async def execute(
        self, query: str = "", limit: int = 3, **kwargs
    ) -> Dict[str, Any]:
        if not query:
            return {"success": False, "error": "Query vuota"}
        try:
            limit = max(1, min(10, int(limit)))
            async with httpx.AsyncClient(
                timeout=10.0, follow_redirects=True
            ) as client:
                response = await client.post(
                    "https://html.duckduckgo.com/html/",
                    data={"q": query, "kl": "it-it"},
                    headers={
                        "User-Agent": "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                                      "AppleWebKit/537.36"
                    }
                )
                response.raise_for_status()

                parser = _DDGResultParser()
                parser.feed(response.text)

                results = []
                seen_urls = set()
                for href, title in parser.results:
                    link = urljoin("https://duckduckgo.com", href)
                    parsed = urlsplit(link)

                    # I link dei risultati spesso passano da /l/?uddg=... .
                    if parsed.hostname and parsed.hostname.endswith("duckduckgo.com"):
                        target = parse_qs(parsed.query).get("uddg", [None])[0]
                        if target:
                            link = unquote(target)
                            parsed = urlsplit(link)

                    if parsed.scheme not in ("http", "https") or not parsed.hostname:
                        continue
                    host = parsed.hostname.lower()
                    if host.endswith("duckduckgo.com") or host.endswith("yandex.com"):
                        continue
                    if len(title) < 3 or link in seen_urls:
                        continue

                    seen_urls.add(link)
                    results.append({"title": title, "url": link})
                    if len(results) >= limit:
                        break

                return {
                    "success": True,
                    "data": {
                        "query": query,
                        "results": results,
                        "count": len(results)
                    }
                }
        except Exception as e:
            log.error("[WebSearch] %s", e)
            return {"success": False, "error": str(e)}
