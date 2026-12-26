"""Synchronous application requests using the native Core dependency graph."""
import ctypes as ct
from dataclasses import dataclass
from typing import Callable, Optional, Tuple


@dataclass
class Dependency:
    """Probe returns (state, detail). Builders finish before returning or raise."""
    probe: Callable[[], Tuple[str, str]]
    build: Optional[Callable[[], None]] = None
    requires_ids: Tuple[str, ...] = ()


@dataclass
class Feature:
    """Only actions registered by the host can be dispatched."""
    requires_ids: Tuple[str, ...]
    execute: Optional[Callable[[], None]] = None


@dataclass(frozen=True)
class DependencyReport:
    id: str
    before: str
    current: str
    buildable: bool
    build_attempted: bool
    detail: str


@dataclass(frozen=True)
class FeatureReport:
    feature: str
    status: str
    subject: str
    message: str
    dependencies: Tuple[DependencyReport, ...]


class _Node(ct.Structure):
    _fields_ = [('id', ct.c_char_p), ('requires_ids', ct.POINTER(ct.c_char_p)),
                ('count', ct.c_size_t), ('actionable', ct.c_int)]


_Dispatch = ct.CFUNCTYPE(ct.c_int, ct.c_void_p, ct.c_int, ct.c_char_p, ct.POINTER(ct.c_char_p))
_Visit = ct.CFUNCTYPE(None, ct.c_void_p, ct.c_char_p, ct.c_char_p, ct.c_int,
                      ct.c_int, ct.c_int, ct.c_int, ct.c_char_p)
_STATES = ('available', 'missing', 'incompatible', 'blocked')


def _identifier(value):
    if not isinstance(value, str) or not value or '\0' in value:
        raise ValueError('Expected a nonempty feature or dependency ID without NUL')
    return value.encode('utf-8')


def request_feature(library, features, dependencies, feature_id, mode='execute', *, cancelled=None):
    """Inspect, prepare or execute a registered feature on the calling thread.

    Pass an explicit shared library path. Builders and execution handlers return
    None on success. A callback exception becomes a failed report. Cancellation
    is cooperative at callback boundaries. No callback survives this call.
    """
    if feature_id not in features:
        raise ValueError('Unknown feature')
    selected = features[feature_id]
    dependencies = dict(dependencies)
    mode_index = ('inspect', 'prepare', 'execute').index(mode)
    entries = [(feature_id, selected.requires_ids, selected.execute)]
    entries.extend((name, node.requires_ids, node.build) for name, node in dependencies.items())
    nodes = (_Node * len(entries))()
    for i, (name, needs, action) in enumerate(entries):
        names = (ct.c_char_p * len(needs))(*map(_identifier, needs))
        nodes[i] = _Node(_identifier(name), names, len(names), action is not None)

    checks = []
    terminal = []
    detail_bytes = b''

    @_Dispatch
    def dispatch(_, phase, name, detail):
        nonlocal detail_bytes
        try:
            if cancelled is not None and cancelled():
                detail[0] = b'Feature request cancelled'
                return -2
            key = name.decode()
            if phase == 0:
                state, message = dependencies[key].probe()
                detail_bytes = message.encode()
                detail[0] = detail_bytes
                return _STATES.index(state)
            action = dependencies[key].build if phase == 1 else selected.execute
            if action() is not None:
                raise ValueError('Feature actions must return None or raise')
            return 0
        except BaseException as error:
            detail_bytes = str(error).encode('utf-8', 'replace')
            detail[0] = detail_bytes
            return -1

    @_Visit
    def visit(_, status, name, before, current, buildable, attempted, detail):
        message = detail.decode('utf-8', 'replace')
        if before < 0:
            terminal.append(FeatureReport(feature_id, status.decode(), name.decode(), message, tuple(checks)))
        else:
            checks.append(DependencyReport(name.decode(), _STATES[before], _STATES[current],
                                           bool(buildable), bool(attempted), message))

    native = ct.CDLL(str(library)).iisdkcore_request_feature
    native.argtypes = [ct.POINTER(_Node), ct.c_size_t, ct.c_int, ct.c_void_p, _Dispatch, _Visit]
    native.restype = ct.c_int
    code = native(nodes, len(nodes), mode_index, None, dispatch, visit)
    if code or not terminal:
        raise ValueError(terminal[0].message if terminal else 'Invalid feature request')
    return terminal[0]
