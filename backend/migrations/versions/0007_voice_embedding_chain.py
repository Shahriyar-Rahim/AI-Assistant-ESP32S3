"""Store a bounded chain of encrypted voice embeddings without audio."""

from alembic import op

from app.database.session import Base
from app import models  # noqa: F401

revision = "0007_voice_embedding_chain"
down_revision = "0006_todo_lists"
branch_labels = None
depends_on = None


def upgrade() -> None:
    Base.metadata.tables["voice_embedding_samples"].create(op.get_bind(), checkfirst=True)


def downgrade() -> None:
    Base.metadata.tables["voice_embedding_samples"].drop(op.get_bind(), checkfirst=True)
