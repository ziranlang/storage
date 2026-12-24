"""Kill the SQLite writer before projection and restart the native reader."""
import os
from pathlib import Path
import signal
import sqlite3
import subprocess
import tempfile


root = Path(__file__).resolve().parents[3]
with tempfile.TemporaryDirectory() as data:
    folder = Path(data) / 'ziran' / 'checkpoint-recovery'
    folder.mkdir(parents=True)
    for name in ('pending', 'replaced', 'staging', 'renamed'):
        target = folder / name
        target.write_bytes(b'initial')
        s = target.stat()
        version = '.'.join(format(v, 'x') for v in (
            s.st_ino, s.st_size, *divmod(s.st_mtime_ns, 10**9), *divmod(s.st_ctime_ns, 10**9)))
        if name in ('staging', 'renamed'):
            staged = folder / f'.checkpoint:{name}:Abc123'
            staged.write_bytes(b'day array')
            version += f':{staged.stat().st_ino:x}:Abc123:-days'
        db = folder / '.ziran:transactions' / name / 'pending.db'
        db.parent.mkdir(parents=True)
        pid = os.fork()
        if pid == 0:
            conn = sqlite3.connect(db)
            conn.execute('PRAGMA synchronous=FULL')
            conn.execute('CREATE TABLE pending(name TEXT PRIMARY KEY,version TEXT NOT NULL,payload BLOB NOT NULL) WITHOUT ROWID')
            conn.execute('INSERT INTO pending VALUES(?,?,?)', (name, version, b'committed'))
            conn.commit()
            if name == 'renamed':
                staged.rename(folder / 'renamed-days')
            os.kill(os.getpid(), signal.SIGKILL)
        assert os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]) == -signal.SIGKILL
    (folder / 'later').write_bytes(b'newer')
    (folder / 'later').replace(folder / 'replaced')
    subprocess.run([root / 'ziran', 'run', Path(__file__).with_suffix('.ts').resolve()],
                   cwd=root, env=dict(os.environ, XDG_DATA_HOME=data), check=True)
    assert (folder / 'pending').read_bytes() == b'committed'
    assert (folder / 'replaced').read_bytes() == b'newer'
    for name in ('staging', 'renamed'):
        assert (folder / name).read_bytes() == b'committed'
        assert (folder / (name + '-days')).read_bytes() == b'day array'
    assert not list(folder.glob('.checkpoint:*'))
    assert not list(folder.rglob('pending.db'))
