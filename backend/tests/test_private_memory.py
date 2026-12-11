import asyncio
import json
from types import SimpleNamespace

import httpx
from cryptography.fernet import Fernet
from sqlalchemy import create_engine, select
from sqlalchemy.orm import sessionmaker

from app.database.session import Base
from app.models import LearnedResponse
from app.services.assistant import private_memory


def test_private_memory_is_encrypted_scoped_and_deletable(tmp_path):
    database_url = f"sqlite:///{tmp_path / 'private.db'}"
    engine = create_engine(database_url)
    Base.metadata.create_all(engine)
    factory = sessionmaker(engine)
    settings = SimpleNamespace(voice_encryption_key=Fernet.generate_key().decode())
    route = lambda user, text, verified=True: private_memory.route(factory, settings, user, text, verified=verified)

    assert "saved" in route("one", "remember that my home address is 12 Example Road", False)
    assert "saved" in route("one", "Remember that my girlfriend's name is Samira.")
    engine.dispose()
    factory = sessionmaker(create_engine(database_url))
    assert "Samira" in route("one", "What is my girlfriend's name?")
    assert "12 Example Road" in route("one", "Where is my home address?")
    assert "couldn't find" in route("two", "What is my girlfriend's name?")
    with factory() as db:
        rows = db.execute(select(LearnedResponse)).scalars().all()
        assert len(rows) == 2
        assert all("Samira" not in str(row.response) and "Example" not in str(row.response) for row in rows)
        assert all(row.tokens == [] and "girlfriend" not in row.prompt for row in rows)
    assert "deleted" in route("one", "Forget my home address")
    assert "couldn't find" in route("one", "Where is my home address?")
    assert "Samira" in route("one", "Who is my girlfriend?")
    assert "deleted" in route("one", "Forget everything")


def test_memory_rejects_secrets_and_does_not_intercept_other_features():
    engine = create_engine("sqlite://")
    Base.metadata.create_all(engine)
    factory = sessionmaker(engine)
    settings = SimpleNamespace(voice_encryption_key=Fernet.generate_key().decode())
    assert "don't teach" in private_memory.route(factory, settings, "u", "remember that my password is secret", verified=True)
    for text in ("remember my face", "remember to call mom", "could you remember to call mom",
                 "what are my reminders", "show my notes"):
        assert private_memory.route(factory, settings, "u", text, verified=True) is None
    settings.voice_encryption_key = ""
    assert "unavailable" in private_memory.route(factory, settings, "u", "remember that my cat is named Pip", verified=True)


def test_natural_teaching_phrases_keep_original_fact():
    engine = create_engine("sqlite://")
    Base.metadata.create_all(engine)
    factory = sessionmaker(engine)
    settings = SimpleNamespace(voice_encryption_key=Fernet.generate_key().decode())
    assert "saved" in private_memory.route(factory, settings, "u", "Could you remember that my cat is called Pip", verified=True)
    assert "Pip" in private_memory.route(factory, settings, "u", "What is my cat called?", verified=True)
    assert "saved" in private_memory.route(
        factory, settings, "u", "Could you memorize that my favorite color is green?", verified=True)
    assert "green" in private_memory.route(
        factory, settings, "u", "What is my favorite color?", verified=True)


def test_conversational_memory_queries_stay_separate_from_tasks():
    for text in (
        "Could you remind me what I told you about my home?",
        "Have I told you my girlfriend's name?",
        "What was her name again?",
        "Can you recall where my keys are?",
    ):
        assert private_memory._is_question(text)
    for text in ("Could you remind me to call mom tomorrow", "What are my reminders?",
                 "Schedule a meeting for tomorrow", "Show my notes"):
        assert not private_memory._is_question(text)


def test_private_memory_uses_python_brain_when_ollama_is_not_configured(tmp_path):
    engine = create_engine(f"sqlite:///{tmp_path / 'local.db'}")
    Base.metadata.create_all(engine)
    factory = sessionmaker(engine)
    settings = SimpleNamespace(
        voice_encryption_key=Fernet.generate_key().decode(),
        mem0_enabled=True,
        private_memory_model="",
    )
    private_memory.route(factory, settings, "u", "remember that my cat is named Pip")

    result = asyncio.run(
        private_memory.semantic_recall(factory, settings, "u", "What is my cat called?"))

    assert "Pip" in result


def test_semantic_recall_is_local_scoped_and_validates_selection(tmp_path, monkeypatch):
    engine = create_engine(f"sqlite:///{tmp_path / 'semantic.db'}")
    Base.metadata.create_all(engine)
    factory = sessionmaker(engine)
    settings = SimpleNamespace(
        voice_encryption_key=Fernet.generate_key().decode(),
        private_memory_model="local-model",
        private_memory_ollama_url="http://127.0.0.1:11434",
    )
    private_memory.route(factory, settings, "one", "remember that my cat is named Pip", verified=True)
    private_memory.route(factory, settings, "two", "remember that my cat is named Spot", verified=True)
    payloads = []
    selection = {"id": 0}

    def handle(request):
        if request.url.path == "/api/show":
            return httpx.Response(200, json={"details": {"format": "gguf"}})
        body = json.loads(request.content)
        payloads.append(json.loads(body["messages"][1]["content"]))
        return httpx.Response(200, json={"message": {"content": json.dumps(selection)}})

    client = httpx.AsyncClient
    monkeypatch.setattr(private_memory.httpx, "AsyncClient",
                        lambda **kwargs: client(transport=httpx.MockTransport(handle), **kwargs))

    def recall(text="What is my cat called?", verified=True):
        return asyncio.run(private_memory.semantic_recall(factory, settings, "one", text, verified=verified))

    assert "Pip" in recall()
    assert payloads[0]["candidates"] == [{"id": 0, "fact": "my cat is named Pip"}]
    assert "Pip" in recall(verified=False)
    assert recall("Forget my pet") is None
    assert len(payloads) == 2
    for selection in ({"id": True}, {"id": 9}, {"id": "0"}, {"id": 0, "extra": 1}):
        assert "Pip" in recall()
    selection = {"id": None}
    assert "couldn't find" in recall()
    settings.private_memory_ollama_url = "http://example.com:11434"
    assert "Pip" in recall()
    assert len(payloads) == 7


def test_semantic_recall_handles_deleted_fact_and_ollama_connection_error(tmp_path, monkeypatch):
    engine = create_engine(f"sqlite:///{tmp_path / 'deleted.db'}")
    Base.metadata.create_all(engine)
    factory = sessionmaker(engine)
    settings = SimpleNamespace(
        voice_encryption_key=Fernet.generate_key().decode(),
        private_memory_model="local-model",
        private_memory_ollama_url="http://127.0.0.1:11434",
    )
    private_memory.route(factory, settings, "one", "remember that my cat is named Pip", verified=True)
    client = httpx.AsyncClient

    def deleted(request):
        if request.url.path == "/api/show":
            return httpx.Response(200, json={"details": {"format": "gguf"}})
        private_memory.route(factory, settings, "one", "forget everything", verified=True)
        return httpx.Response(200, json={"message": {"content": '{"id":0}'}})

    monkeypatch.setattr(private_memory.httpx, "AsyncClient",
                        lambda **kwargs: client(transport=httpx.MockTransport(deleted), **kwargs))
    recall = lambda text="What is my pet called?": asyncio.run(private_memory.semantic_recall(
        factory, settings, "one", text, verified=True))
    assert "no longer available" in recall()
    private_memory.route(factory, settings, "one", "remember that my cat is named Pip", verified=True)

    def disconnected(request):
        raise httpx.ConnectError("connection refused", request=request)

    monkeypatch.setattr(private_memory.httpx, "AsyncClient", lambda **kwargs: client(
        transport=httpx.MockTransport(disconnected), **kwargs))
    assert "Pip" in recall("What is my cat called?")


def test_semantic_recall_rejects_remote_model_before_sending_facts(tmp_path, monkeypatch):
    engine = create_engine(f"sqlite:///{tmp_path / 'remote.db'}")
    Base.metadata.create_all(engine)
    factory = sessionmaker(engine)
    settings = SimpleNamespace(voice_encryption_key=Fernet.generate_key().decode(),
                               private_memory_model="remote", private_memory_ollama_url="http://127.0.0.1:11434")
    private_memory.route(factory, settings, "one", "remember that my cat is named Pip", verified=True)
    paths = []

    def handle(request):
        paths.append(request.url.path)
        assert b"Pip" not in request.content
        return httpx.Response(200, json={"remote_host": "https://example.com", "details": {"format": "gguf"}})

    client = httpx.AsyncClient
    monkeypatch.setattr(private_memory.httpx, "AsyncClient",
                        lambda **kwargs: client(transport=httpx.MockTransport(handle), **kwargs))
    result = asyncio.run(private_memory.semantic_recall(
        factory, settings, "one", "What is my cat called?", verified=True))
    assert "Pip" in result
    assert paths == ["/api/show"]
