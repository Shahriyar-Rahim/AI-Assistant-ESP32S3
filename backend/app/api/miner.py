import asyncio
import hashlib
import hmac
import re
from typing import Literal

from fastapi import APIRouter, Depends, HTTPException, Request
from pydantic import BaseModel, ConfigDict, Field
from sqlalchemy import select

from app.api.dependencies import require_user
from app.models import Device, MinerShareEvent, User

router = APIRouter(prefix="/miner")
EVENT_ID_PATTERN = re.compile(r"^[a-fA-F0-9-]{1,64}$")
NONCE_PATTERN = re.compile(r"^[a-fA-F0-9]{8}$")
HASH_PATTERN = re.compile(r"^[a-fA-F0-9]{64}$")
DEVICE_ID_PATTERN = re.compile(r"^[a-zA-Z0-9._-]{1,128}$")


class MinerEventSubmission(BaseModel):
    model_config = ConfigDict(extra="forbid")

    event_id: str = Field(min_length=1, max_length=64)
    outcome: Literal["accepted", "rejected", "unknown"]
    job_id: str = Field(min_length=1, max_length=64)
    nonce: str = Field(min_length=8, max_length=8)
    share_hash: str = Field(min_length=64, max_length=64)
    share_difficulty: float = Field(ge=0, le=1e30, allow_inf_nan=False)
    pool_difficulty: float = Field(gt=0, le=1e9, allow_inf_nan=False)
    block_candidate: bool


def _authorized_device(request: Request, device_id: str) -> bool:
    supplied = request.headers.get("authorization", "")
    token = supplied.removeprefix("Bearer ").strip() if supplied.startswith("Bearer ") else ""
    if not token or not DEVICE_ID_PATTERN.fullmatch(device_id):
        return False
    with request.app.state.db_factory() as db:
        device = db.get(Device, device_id)
        if device is not None:
            digest = hashlib.sha256(token.encode()).hexdigest()
            return hmac.compare_digest(digest, device.credential_hash)
    settings = request.app.state.settings
    return bool(
        settings.app_env != "production"
        and settings.device_token
        and hmac.compare_digest(token, settings.device_token)
    )


def _event_dict(event: MinerShareEvent) -> dict[str, object]:
    return {
        "event_id": event.id,
        "device_id": event.device_id,
        "created_at": event.created_at.isoformat(),
        "outcome": event.outcome,
        "job_id": event.job_id,
        "nonce": event.nonce,
        "share_hash": event.share_hash,
        "share_difficulty": event.share_difficulty,
        "pool_difficulty": event.pool_difficulty,
        "block_candidate": event.block_candidate,
    }


@router.post("/devices/{device_id}/events")
async def submit_miner_event(
    device_id: str,
    body: MinerEventSubmission,
    request: Request,
) -> dict[str, object]:
    if (
        not EVENT_ID_PATTERN.fullmatch(body.event_id)
        or not NONCE_PATTERN.fullmatch(body.nonce)
        or not HASH_PATTERN.fullmatch(body.share_hash)
    ):
        raise HTTPException(422, "event id, nonce, or share hash has an invalid format")
    if not await asyncio.to_thread(_authorized_device, request, device_id):
        raise HTTPException(401, "device authentication failed")

    with request.app.state.db_factory() as db:
        event = db.get(MinerShareEvent, body.event_id)
        if event is not None:
            if (
                event.device_id != device_id
                or event.job_id != body.job_id
                or event.nonce != body.nonce
                or event.share_hash != body.share_hash.lower()
                or event.block_candidate != body.block_candidate
            ):
                raise HTTPException(409, "event id is already used for a different share")
            if event.outcome in ("accepted", "rejected") and event.outcome != body.outcome:
                raise HTTPException(409, "share outcome conflicts with the stored result")
            if event.outcome == "unknown" and body.outcome in ("accepted", "rejected"):
                event.outcome = body.outcome
                event.share_difficulty = body.share_difficulty
                event.pool_difficulty = body.pool_difficulty
                db.commit()
            return {"stored": True, "duplicate": True, "event_id": event.id}

        event = MinerShareEvent(
            id=body.event_id,
            device_id=device_id,
            outcome=body.outcome,
            job_id=body.job_id,
            nonce=body.nonce.lower(),
            share_hash=body.share_hash.lower(),
            share_difficulty=body.share_difficulty,
            pool_difficulty=body.pool_difficulty,
            block_candidate=body.block_candidate,
        )
        db.add(event)
        db.commit()
        return {"stored": True, "duplicate": False, "event_id": event.id}


@router.get("/events")
def list_miner_events(
    request: Request,
    device_id: str | None = None,
    limit: int = 100,
    _: User = Depends(require_user),
) -> dict[str, list[dict[str, object]]]:
    if limit < 1 or limit > 500:
        raise HTTPException(422, "limit must be between 1 and 500")
    query = select(MinerShareEvent).order_by(MinerShareEvent.created_at.desc())
    if device_id is not None:
        query = query.where(MinerShareEvent.device_id == device_id)
    with request.app.state.db_factory() as db:
        events = db.execute(query.limit(limit)).scalars().all()
        return {"events": [_event_dict(event) for event in events]}
