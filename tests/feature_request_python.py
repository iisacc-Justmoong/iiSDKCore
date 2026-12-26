"""Verify the Python application boundary through the shared Core runtime."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'src/python'))
from iisdkcore_features import Feature, Dependency, request_feature


def main(library):
    calls = []
    ready = set()

    def tool(name):
        def build():
            calls.append(name)
            ready.add(name)
        return Dependency(lambda: ('available' if name in ready else 'missing', name), build)

    dependencies = {'runtime': tool('runtime'), 'encoder': tool('encoder')}
    dependencies['encoder'].requires_ids = ('runtime',)
    features = {'video': Feature(('encoder', 'runtime'), lambda: calls.append('video'))}
    report = request_feature(library, features, dependencies, 'video', 'inspect')
    assert report.status == 'needs_build' and not calls
    report = request_feature(library, features, dependencies, 'video')
    assert report.status == 'executed' and calls == ['runtime', 'encoder', 'video']
    assert report.dependencies[0].before == 'missing' and report.dependencies[0].current == 'available'
    assert report.dependencies[0].build_attempted
    assert request_feature(library, features, dependencies, 'video', 'prepare').status == 'ready'
    assert len(calls) == 3
    dependencies['encoder'] = Dependency(lambda: ('blocked', 'platform'))
    report = request_feature(library, features, dependencies, 'video')
    assert report.status == 'blocked' and report.dependencies[0].detail == 'platform'
    dependencies['encoder'] = Dependency(lambda: ('incompatible', 'wrong version'), lambda: None)
    assert request_feature(library, features, dependencies, 'video').status == 'verification_failed'
    assert len(calls) == 3

    def failure():
        raise RuntimeError('builder failed')

    dependencies['encoder'].build = failure
    report = request_feature(library, features, dependencies, 'video')
    assert report.status == 'build_failed' and report.subject == 'encoder' and 'builder failed' in report.message
    dependencies['encoder'].requires_ids = ('encoder',)
    try:
        request_feature(library, features, dependencies, 'video')
    except ValueError as error:
        assert 'cycle' in str(error).lower()
    else:
        raise AssertionError('cycle admitted')
    assert len(calls) == 3


if __name__ == '__main__':
    main(sys.argv[1])
