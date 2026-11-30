"""Persistent OAuth 2.1 Authorization Server provider for redfin-mcp."""

from __future__ import annotations

import hmac
import json
import os
import secrets
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from mcp.server.auth.provider import (
    AccessToken,
    AuthorizationCode,
    AuthorizationParams,
    OAuthAuthorizationServerProvider,
    RefreshToken,
    TokenError,
    construct_redirect_uri,
)
from mcp.shared.auth import OAuthClientInformationFull, OAuthToken

ACCESS_TOKEN_TTL_S = 24 * 3600
REFRESH_TOKEN_TTL_S = 30 * 24 * 3600
AUTH_CODE_TTL_S = 300
PENDING_AUTH_TTL_S = 600

LOGIN_WINDOW_S = 15 * 60
LOGIN_MAX_FAILURES = 5


@dataclass
class PendingAuthRequest:
    req_id: str
    client: OAuthClientInformationFull
    params: AuthorizationParams
    created_at: float


class RedfinOAuthProvider(
    OAuthAuthorizationServerProvider[AuthorizationCode, RefreshToken, AccessToken]
):
    """OAuth 2.1 provider with JSON persistence, static clients, and rate-limited login."""

    def __init__(
        self,
        *,
        issuer_url: str,
        auth_secret: str,
        state_file: Path,
        static_clients_file: Path | None = None,
        static_clients_json: str = "",
        default_scopes: list[str] | None = None,
    ) -> None:
        self.issuer_url = issuer_url.rstrip("/")
        self.auth_secret = auth_secret
        self.state_file = state_file
        self.static_clients_file = static_clients_file
        self.static_clients_json = static_clients_json
        self.default_scopes = default_scopes or ["redfin"]

        self.clients: dict[str, OAuthClientInformationFull] = {}
        self.access_tokens: dict[str, AccessToken] = {}
        self.refresh_tokens: dict[str, RefreshToken] = {}
        self.token_links: dict[str, str] = {}

        # Ephemeral in-memory authorization & brute-force tracking state.
        self.pending_auth: dict[str, PendingAuthRequest] = {}
        self.auth_codes: dict[str, AuthorizationCode] = {}
        self.login_failures: dict[str, list[float]] = {}

        self._load_state()
        self._load_static_clients()

    def _load_static_clients(self) -> None:
        entries: list[dict[str, Any]] = []
        if self.static_clients_file and self.static_clients_file.exists():
            try:
                loaded = json.loads(self.static_clients_file.read_text(encoding="utf-8"))
                if isinstance(loaded, list):
                    entries.extend(loaded)
            except Exception:
                pass
        if self.static_clients_json:
            try:
                loaded = json.loads(self.static_clients_json)
                if isinstance(loaded, list):
                    entries.extend(loaded)
            except Exception:
                pass

        for item in entries:
            if not isinstance(item, dict) or not item.get("client_id"):
                continue
            normalized = {
                "grant_types": ["authorization_code", "refresh_token"],
                "response_types": ["code"],
                "token_endpoint_auth_method": "client_secret_post",
                "scope": " ".join(self.default_scopes),
                **item,
            }
            if not normalized.get("client_secret") and normalized.get("token_endpoint_auth_method") != "none":
                normalized["token_endpoint_auth_method"] = "none"
            try:
                client = OAuthClientInformationFull.model_validate(normalized)
                self.clients[client.client_id] = client
            except Exception:
                continue

    def _load_state(self) -> None:
        if not self.state_file.exists():
            return
        try:
            raw = json.loads(self.state_file.read_text(encoding="utf-8"))
        except Exception:
            return

        now = time.time()
        for cid, cdata in raw.get("clients", {}).items():
            try:
                self.clients[cid] = OAuthClientInformationFull.model_validate(cdata)
            except Exception:
                continue

        for tok, tdata in raw.get("access_tokens", {}).items():
            try:
                at = AccessToken.model_validate(tdata)
                if at.expires_at is None or at.expires_at > now:
                    self.access_tokens[tok] = at
            except Exception:
                continue

        for tok, rdata in raw.get("refresh_tokens", {}).items():
            try:
                rt = RefreshToken.model_validate(rdata)
                if rt.expires_at is None or rt.expires_at > now:
                    self.refresh_tokens[tok] = rt
            except Exception:
                continue

        for k, v in raw.get("token_links", {}).items():
            if (k in self.access_tokens or k in self.refresh_tokens) and (
                v in self.access_tokens or v in self.refresh_tokens
            ):
                self.token_links[k] = v

    def _save_state(self) -> None:
        self.state_file.parent.mkdir(parents=True, exist_ok=True)
        payload = {
            "clients": {cid: c.model_dump(mode="json") for cid, c in self.clients.items()},
            "access_tokens": {
                tok: at.model_dump(mode="json") for tok, at in self.access_tokens.items()
            },
            "refresh_tokens": {
                tok: rt.model_dump(mode="json") for tok, rt in self.refresh_tokens.items()
            },
            "token_links": self.token_links,
        }
        tmp = self.state_file.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(payload, indent=2), encoding="utf-8")
        try:
            os.chmod(tmp, 0o600)
        except OSError:
            pass
        os.replace(tmp, self.state_file)

    def _prune_ephemeral(self) -> None:
        now = time.time()
        expired_pending = [
            rid
            for rid, req in self.pending_auth.items()
            if now - req.created_at > PENDING_AUTH_TTL_S
        ]
        for rid in expired_pending:
            del self.pending_auth[rid]

        expired_codes = [
            code for code, ac in self.auth_codes.items() if ac.expires_at < now
        ]
        for code in expired_codes:
            del self.auth_codes[code]

    def _prune_login_failures(self, ip: str, now: float) -> list[float]:
        cutoff = now - LOGIN_WINDOW_S
        recent = [ts for ts in self.login_failures.get(ip, []) if ts > cutoff]
        if recent:
            self.login_failures[ip] = recent
        else:
            self.login_failures.pop(ip, None)
        return recent

    def check_login_rate_limit(self, ip: str) -> int | None:
        """Return retry-after seconds if IP exceeded failed-login threshold, else None."""
        now = time.time()
        recent = self._prune_login_failures(ip, now)
        if len(recent) >= LOGIN_MAX_FAILURES:
            oldest = recent[0]
            return max(1, int((oldest + LOGIN_WINDOW_S) - now))
        return None

    def record_login_failure(self, ip: str) -> None:
        now = time.time()
        recent = self._prune_login_failures(ip, now)
        recent.append(now)
        self.login_failures[ip] = recent

    def clear_login_failures(self, ip: str) -> None:
        self.login_failures.pop(ip, None)

    def verify_passphrase(self, candidate: str) -> bool:
        return hmac.compare_digest(candidate.encode("utf-8"), self.auth_secret.encode("utf-8"))

    def get_pending_request(self, req_id: str) -> PendingAuthRequest | None:
        self._prune_ephemeral()
        return self.pending_auth.get(req_id)

    def complete_authorization(self, req_id: str, approved: bool) -> str:
        """Finalize an authorization request and return the client redirect URI."""
        self._prune_ephemeral()
        pending = self.pending_auth.pop(req_id, None)
        if pending is None:
            raise KeyError("Authorization request expired or not found")

        redirect_base = str(pending.params.redirect_uri)
        state = pending.params.state

        if not approved:
            return construct_redirect_uri(
                redirect_base,
                error="access_denied",
                error_description="Owner denied access",
                state=state,
            )

        code = secrets.token_urlsafe(32)
        scopes = (
            list(pending.params.scopes)
            if pending.params.scopes
            else list(self.default_scopes)
        )
        self.auth_codes[code] = AuthorizationCode(
            code=code,
            scopes=scopes,
            expires_at=time.time() + AUTH_CODE_TTL_S,
            client_id=pending.client.client_id or "",
            code_challenge=pending.params.code_challenge,
            redirect_uri=pending.params.redirect_uri,
            redirect_uri_provided_explicitly=pending.params.redirect_uri_provided_explicitly,
            resource=pending.params.resource,
            subject="owner",
        )
        return construct_redirect_uri(redirect_base, code=code, state=state)

    async def get_client(self, client_id: str) -> OAuthClientInformationFull | None:
        return self.clients.get(client_id)

    async def register_client(self, client_info: OAuthClientInformationFull) -> None:
        if not client_info.client_id:
            client_info.client_id = secrets.token_urlsafe(16)
        self.clients[client_info.client_id] = client_info
        self._save_state()

    async def authorize(
        self, client: OAuthClientInformationFull, params: AuthorizationParams
    ) -> str:
        self._prune_ephemeral()
        req_id = secrets.token_urlsafe(24)
        self.pending_auth[req_id] = PendingAuthRequest(
            req_id=req_id,
            client=client,
            params=params,
            created_at=time.time(),
        )
        return f"{self.issuer_url}/oauth/login?req={req_id}"

    async def load_authorization_code(
        self, client: OAuthClientInformationFull, authorization_code: str
    ) -> AuthorizationCode | None:
        self._prune_ephemeral()
        ac = self.auth_codes.get(authorization_code)
        if ac is None or ac.client_id != client.client_id:
            return None
        return ac

    def _issue_token_pair(
        self,
        *,
        client_id: str,
        scopes: list[str],
        resource: str | None,
        subject: str | None,
    ) -> OAuthToken:
        now = int(time.time())
        access_str = secrets.token_urlsafe(32)
        refresh_str = secrets.token_urlsafe(32)

        self.access_tokens[access_str] = AccessToken(
            token=access_str,
            client_id=client_id,
            scopes=scopes,
            expires_at=now + ACCESS_TOKEN_TTL_S,
            resource=resource,
            subject=subject,
        )
        self.refresh_tokens[refresh_str] = RefreshToken(
            token=refresh_str,
            client_id=client_id,
            scopes=scopes,
            expires_at=now + REFRESH_TOKEN_TTL_S,
            resource=resource,
            subject=subject,
        )
        self.token_links[access_str] = refresh_str
        self.token_links[refresh_str] = access_str
        self._save_state()

        return OAuthToken(
            access_token=access_str,
            token_type="Bearer",
            expires_in=ACCESS_TOKEN_TTL_S,
            scope=" ".join(scopes) if scopes else None,
            refresh_token=refresh_str,
        )

    async def exchange_authorization_code(
        self, client: OAuthClientInformationFull, authorization_code: AuthorizationCode
    ) -> OAuthToken:
        stored = self.auth_codes.pop(authorization_code.code, None)
        if stored is None or stored.client_id != client.client_id:
            raise TokenError(error="invalid_grant", error_description="Authorization code invalid or already used")
        if stored.expires_at < time.time():
            raise TokenError(error="invalid_grant", error_description="Authorization code expired")

        return self._issue_token_pair(
            client_id=client.client_id or stored.client_id,
            scopes=list(stored.scopes),
            resource=stored.resource,
            subject=stored.subject,
        )

    async def load_refresh_token(
        self, client: OAuthClientInformationFull, refresh_token: str
    ) -> RefreshToken | None:
        rt = self.refresh_tokens.get(refresh_token)
        if rt is None or rt.client_id != client.client_id:
            return None
        if rt.expires_at is not None and rt.expires_at < time.time():
            self.refresh_tokens.pop(refresh_token, None)
            self._save_state()
            return None
        return rt

    async def exchange_refresh_token(
        self,
        client: OAuthClientInformationFull,
        refresh_token: RefreshToken,
        scopes: list[str],
    ) -> OAuthToken:
        old_rt = self.refresh_tokens.pop(refresh_token.token, None)
        if old_rt is None or old_rt.client_id != client.client_id:
            raise TokenError(error="invalid_grant", error_description="Refresh token invalid")
        linked_at = self.token_links.pop(refresh_token.token, None)
        if linked_at:
            self.access_tokens.pop(linked_at, None)
            self.token_links.pop(linked_at, None)

        new_scopes = list(scopes) if scopes else list(old_rt.scopes)
        return self._issue_token_pair(
            client_id=client.client_id or old_rt.client_id,
            scopes=new_scopes,
            resource=old_rt.resource,
            subject=old_rt.subject,
        )

    async def load_access_token(self, token: str) -> AccessToken | None:
        at = self.access_tokens.get(token)
        if at is None:
            return None
        if at.expires_at is not None and at.expires_at < time.time():
            self.access_tokens.pop(token, None)
            self._save_state()
            return None
        return at

    async def revoke_token(self, token: AccessToken | RefreshToken) -> None:
        tok_str = token.token
        changed = False
        if tok_str in self.access_tokens:
            self.access_tokens.pop(tok_str, None)
            changed = True
        if tok_str in self.refresh_tokens:
            self.refresh_tokens.pop(tok_str, None)
            changed = True

        partner = self.token_links.pop(tok_str, None)
        if partner:
            self.access_tokens.pop(partner, None)
            self.refresh_tokens.pop(partner, None)
            self.token_links.pop(partner, None)
            changed = True

        if changed:
            self._save_state()
