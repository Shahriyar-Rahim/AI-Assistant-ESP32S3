"""Compact backend memory snapshot for connected devices with onboard storage."""

from __future__ import annotations

import json
import logging
from datetime import datetime, timezone

from sqlalchemy import func, select

from app.models import AuditLog, Note, Todo

MAX_SNAPSHOT_BYTES = 1_500
logger = logging.getLogger(__name__)

# The current device storage path is plaintext. Do not send snapshots until an
# authenticated encrypted protocol and protected device key provisioning exist.
MEMORY_SYNC_ENCRYPTION_READY = False


def _utc_iso(value: datetime) -> str:
    normalized = value.replace(tzinfo=timezone.utc) if value.tzinfo is None else value.astimezone(timezone.utc)
    return normalized.isoformat()


def build_memory_snapshot(db_factory, device_id: str) -> dict[str, object]:
    with db_factory() as db:
        notes = db.execute(select(Note).order_by(Note.created_at.desc()).limit(2)).scalars().all()
        todos = db.execute(
            select(Todo).order_by(Todo.completed, Todo.due_at.is_(None), Todo.due_at, Todo.created_at.desc()).limit(4)
        ).scalars().all()
        action_counts = db.execute(
            select(AuditLog.action, func.count())
            .where(AuditLog.device_id == device_id, AuditLog.source == "device")
            .group_by(AuditLog.action)
            .order_by(func.count().desc(), AuditLog.action)
            .limit(5)
        ).all()

    notes_data = [
        {"id": note.id, "body": note.body[:256], "created_at": _utc_iso(note.created_at)}
        for note in notes
    ]
    todos_data = [
            {
                "id": todo.id,
                "title": todo.title[:96],
                "due_at": _utc_iso(todo.due_at) if todo.due_at else None,
                "completed": todo.completed,
                "created_at": _utc_iso(todo.created_at),
            }
            for todo in todos
    ]
    action_counts_data = [{"action": action[:64], "count": count} for action, count in action_counts]
    snapshot: dict[str, object] = {
        "version": 1,
        "synced_at": datetime.now(timezone.utc).isoformat(),
        "notes": notes_data,
        "todos": todos_data,
        "action_counts": action_counts_data,
    }

    while len(json.dumps(snapshot, separators=(",", ":")).encode("utf-8")) > MAX_SNAPSHOT_BYTES:
        if notes_data:
            notes_data.pop()
        elif todos_data:
            todos_data.pop()
        elif action_counts_data:
            action_counts_data.pop()
        else:
            break
    return snapshot


async def push_memory_snapshot(application, device_id: str, websocket) -> None:
    if not MEMORY_SYNC_ENCRYPTION_READY:
        logger.warning("Skipping memory sync for %s: encrypted device sync is not provisioned", device_id)
        return

    import asyncio
    from uuid import uuid4

    snapshot = await asyncio.to_thread(
        build_memory_snapshot,
        application.state.db_factory,
        device_id,
    )
    await websocket.send_json({
        "protocol_version": 1,
        "message_id": f"memory-{uuid4()}",
        "device_id": device_id,
        "timestamp": datetime.now(timezone.utc).isoformat(),
        "type": "memory.sync",
        "payload": snapshot,
    })
