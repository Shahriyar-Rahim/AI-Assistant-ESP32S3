import asyncio
import json
from types import SimpleNamespace

from sqlalchemy import create_engine
from sqlalchemy.orm import sessionmaker

from app.database.session import Base
from app import models  # noqa: F401
from app.models import AuditLog, Note, Todo
from app.services.memory_sync import MAX_SNAPSHOT_BYTES, build_memory_snapshot, push_memory_snapshot


def test_memory_snapshot_contains_backend_records_and_device_action_counts():
    engine = create_engine("sqlite://")
    Base.metadata.create_all(engine)
    factory = sessionmaker(engine, expire_on_commit=False)
    with factory() as db:
        db.add_all([
            Note(body="Remember this"),
            Todo(title="Finish the task"),
            AuditLog(
                event_type="assistant.command",
                source="device",
                device_id="device-a",
                action="played game",
                result="success",
            ),
            AuditLog(
                event_type="assistant.command",
                source="device",
                device_id="device-b",
                action="unrelated action",
                result="success",
            ),
        ])
        db.commit()

    snapshot = build_memory_snapshot(factory, "device-a")

    assert snapshot["notes"][0]["body"] == "Remember this"
    assert snapshot["todos"][0]["title"] == "Finish the task"
    assert snapshot["action_counts"] == [{"action": "played game", "count": 1}]
    assert len(json.dumps(snapshot, separators=(",", ":")).encode("utf-8")) <= MAX_SNAPSHOT_BYTES


def test_memory_snapshot_is_not_sent_before_encrypted_sync_is_provisioned():
    class WebSocket:
        sent = False

        async def send_json(self, message):
            self.sent = True

    websocket = WebSocket()
    application = SimpleNamespace(state=SimpleNamespace(db_factory=None))

    asyncio.run(push_memory_snapshot(application, "device-a", websocket))

    assert websocket.sent is False
