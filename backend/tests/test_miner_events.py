from fastapi.testclient import TestClient

from app.core.config import Settings
from app.main import create_app
from app.models import MinerShareEvent


def make_client(tmp_path):
    settings = Settings(
        database_url=f"sqlite:///{tmp_path / 'miner.db'}",
        device_token="development-device-token",
        simulator_token="sim-test",
        allowed_origins=(),
        max_audio_frame_bytes=4096,
        vad_rms_threshold=450,
        vad_end_silence_ms=900,
        auth_signing_secret="test-signing-secret-that-is-long-enough",
        bootstrap_admin_username="admin",
        bootstrap_admin_password="test-password-that-is-long",
    )
    client = TestClient(create_app(settings))
    client.__enter__()
    login = client.post("/api/v1/auth/login", json={
        "username": "admin",
        "password": "test-password-that-is-long",
    })
    assert login.status_code == 200
    client.headers.update({"Authorization": f"Bearer {login.json()['access_token']}"})
    return client


def test_miner_share_is_device_authenticated_and_idempotent(tmp_path) -> None:
    with make_client(tmp_path) as client:
        registration = client.post(
            "/api/v1/devices/register",
            json={"device_id": "miner-test", "name": "Miner test"},
        )
        token = registration.json()["device_token"]
        event = {
            "event_id": "a1b2c3d4e5f60718",
            "outcome": "accepted",
            "job_id": "job-42",
            "nonce": "deadbeef",
            "share_hash": "0" * 64,
            "share_difficulty": 2.5,
            "pool_difficulty": 1.0,
            "block_candidate": False,
        }

        assert client.post(
            "/api/v1/miner/devices/miner-test/events",
            json=event,
            headers={"Authorization": ""},
        ).status_code == 401
        saved = client.post(
            "/api/v1/miner/devices/miner-test/events",
            json=event,
            headers={"Authorization": f"Bearer {token}"},
        )
        assert saved.status_code == 200
        assert saved.json()["duplicate"] is False
        duplicate = client.post(
            "/api/v1/miner/devices/miner-test/events",
            json=event,
            headers={"Authorization": f"Bearer {token}"},
        )
        assert duplicate.status_code == 200
        assert duplicate.json()["duplicate"] is True
        rows = client.get("/api/v1/miner/events?device_id=miner-test").json()["events"]
        assert len(rows) == 1
        assert rows[0]["nonce"] == "deadbeef"
        assert rows[0]["outcome"] == "accepted"
        with client.app.state.db_factory() as db:
            assert db.get(MinerShareEvent, event["event_id"]) is not None

        uncertain = {**event, "event_id": "1122334455667788", "outcome": "unknown"}
        first_result = client.post(
            "/api/v1/miner/devices/miner-test/events",
            json=uncertain,
            headers={"Authorization": f"Bearer {token}"},
        )
        assert first_result.status_code == 200
        resolved_result = client.post(
            "/api/v1/miner/devices/miner-test/events",
            json={**uncertain, "outcome": "accepted"},
            headers={"Authorization": f"Bearer {token}"},
        )
        assert resolved_result.status_code == 200
        rows = client.get("/api/v1/miner/events?device_id=miner-test").json()["events"]
        assert len(rows) == 2
        assert next(row for row in rows if row["event_id"] == uncertain["event_id"])["outcome"] == "accepted"


def test_miner_event_schema_rejects_private_or_unexpected_fields(tmp_path) -> None:
    with make_client(tmp_path) as client:
        invalid = {
            "event_id": "a1b2c3d4e5f60718",
            "outcome": "accepted",
            "job_id": "job-42",
            "nonce": "not-hex!!",
            "share_hash": "0" * 64,
            "share_difficulty": 2.5,
            "pool_difficulty": 1.0,
            "block_candidate": False,
            "private_key": "must-not-be-accepted",
        }
        response = client.post(
            "/api/v1/miner/devices/miner-test/events",
            json=invalid,
            headers={"Authorization": "Bearer development-device-token"},
        )
        assert response.status_code == 422
