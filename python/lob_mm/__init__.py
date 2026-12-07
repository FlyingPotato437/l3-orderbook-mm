"""lob_mm: queue-aware Avellaneda-Stoikov + OFI market-making simulator on an exact L3 FIFO book."""
from . import _lob_core as core  # noqa: F401
from ._lob_core import (  # noqa: F401
    BookConfig,
    EventType,
    GeneratorConfig,
    L3Event,
    OrderBook,
    QueueSimBook,
    Side,
    generate_synthetic_events,
    read_itch_events,
    read_mbo_events,
)

__all__ = [
    "BookConfig", "EventType", "GeneratorConfig", "L3Event", "OrderBook", "QueueSimBook",
    "Side", "generate_synthetic_events", "read_itch_events", "read_mbo_events", "core",
]
