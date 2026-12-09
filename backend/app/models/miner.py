from datetime import datetime, timezone

from sqlalchemy import Boolean, DateTime, Float, Index, String
from sqlalchemy.orm import Mapped, mapped_column

from app.database.session import Base


class MinerShareEvent(Base):
    __tablename__ = "miner_share_events"
    __table_args__ = (
        Index("ix_miner_share_events_device_created", "device_id", "created_at"),
    )

    id: Mapped[str] = mapped_column(String(64), primary_key=True)
    device_id: Mapped[str] = mapped_column(String(128), nullable=False)
    created_at: Mapped[datetime] = mapped_column(
        DateTime(timezone=True), default=lambda: datetime.now(timezone.utc), nullable=False
    )
    outcome: Mapped[str] = mapped_column(String(16), nullable=False)
    job_id: Mapped[str] = mapped_column(String(64), nullable=False)
    nonce: Mapped[str] = mapped_column(String(8), nullable=False)
    share_hash: Mapped[str] = mapped_column(String(64), nullable=False)
    share_difficulty: Mapped[float] = mapped_column(Float, nullable=False)
    pool_difficulty: Mapped[float] = mapped_column(Float, nullable=False)
    block_candidate: Mapped[bool] = mapped_column(Boolean, nullable=False, default=False)
