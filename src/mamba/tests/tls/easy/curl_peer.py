"""Run libcurl with strict protocol selection, certificate checks and no proxy."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, closing
import io
import os
import subprocess

from curl_cffi import Curl, CurlHttpVersion, CurlInfo, CurlOpt


def transfer(curl, work, url, version, force, body):
    curl.reset()
    curl.setopt(CurlOpt.PROXY, '')
    curl.setopt(CurlOpt.CAINFO, str((work / 'root.pem').resolve()))
    curl.setopt(CurlOpt.HTTP_VERSION, force)
    curl.setopt(CurlOpt.TIMEOUT, 25)
    curl.setopt(CurlOpt.SSL_VERIFYPEER, 1)
    curl.setopt(CurlOpt.SSL_VERIFYHOST, 2)
    # The fixture uses an Ed25519 certificate with a hybrid share.
    curl.setopt(CurlOpt.SSL_EC_CURVES, 'X25519MLKEM768:X25519')
    curl.setopt(CurlOpt.SSL_SIG_HASH_ALGS, 'ed25519')
    curl.setopt(CurlOpt.HTTP3_SSL_EC_CURVES, 'X25519MLKEM768:X25519')
    curl.setopt(CurlOpt.HTTP3_SIG_HASH_ALGS, 'ed25519')
    result = io.BytesIO()
    curl.setopt(CurlOpt.WRITEDATA, result)
    curl.setopt(CurlOpt.URL, url)
    if body is None:
        curl.setopt(CurlOpt.HTTPGET, 1)
    else:
        curl.setopt(CurlOpt.POSTFIELDSIZE, len(body))
        curl.setopt(CurlOpt.POSTFIELDS, body)
        curl.setopt(CurlOpt.HTTPHEADER, [b'Content-Type: application/octet-stream', b'Expect:', b'X-Peer: libcurl'])
    curl.perform()
    assert curl.getinfo(CurlInfo.HTTP_VERSION) == version
    assert curl.getinfo(CurlInfo.RESPONSE_CODE) == 200
    assert result.getvalue() == (b'done' if body is None else body)
    return curl.getinfo(CurlInfo.NUM_CONNECTS), curl.getinfo(CurlInfo.CONN_ID)


def check_listener(work, app, protocols, lengths, timeout):
    env = dict(os.environ, JVAV_TEST_RETRY='1')
    for key in ('JVAV_TEST_PEER', 'JVAV_H3_MODES', 'JVAV_TEST_H3SPEC', 'JVAV_TEST_AIO'):
        env.pop(key, None)
    with subprocess.Popen([app], cwd=work, env=env, stdout=subprocess.PIPE, text=True) as server:
        try:
            port = int(server.stdout.readline())
            base = f'https://127.0.0.1:{port}'
            with ExitStack() as resources:
                clients = [resources.enter_context(closing(Curl())) for _ in protocols]
                connections = {}
                with ThreadPoolExecutor(max_workers=len(clients)) as workers:
                    for index, length in enumerate(lengths):
                        # One request per handle at a time. Distinct binary
                        # payloads make a response on the wrong stream visible.
                        pending = {}
                        for curl, (version, force) in zip(clients, protocols):
                            pattern = bytes((i + index + int(version)) % 256 for i in range(256))
                            data = (pattern * (1 + length // 256))[:length]
                            pending[version] = workers.submit(transfer, curl, work, base + '/echo', version, force, data)
                        for version, future in pending.items():
                            connected, current = future.result()
                            if index == 0:
                                assert connected == 1
                                connections[version] = current
                            else:
                                assert connected == 0 and connections[version] == current
                version, force = protocols[-1]
                assert transfer(clients[-1], work, base + '/stop', version, force, None) == (0, connections[version])
                # Keep all other connections open while the listener drains.
                assert server.wait(timeout=timeout) == 0
        finally:
            if server.poll() is None:
                server.terminate()


def check_curl(work, app):
    protocols = [(CurlHttpVersion.V1_1, CurlHttpVersion.V1_1), (CurlHttpVersion.V2_0, CurlHttpVersion.V2_PRIOR_KNOWLEDGE), (CurlHttpVersion.V3, CurlHttpVersion.V3ONLY)]
    for version, force in protocols[1:]:
        check_listener(work, app, [(version, force)], (1, 16384, 65536, 100000), 15)
        print(f'libcurl {version.name} passed CA verification, five exchanges and connection reuse', flush=True)

    # Cross frame and flow-control boundaries, then the HTTP/3 body limit.
    lengths = (0, 1, 16383, 16384, 16385, 65535, 65536, 65537, 1048577, 8388608, 4)
    check_listener(work, app, protocols, lengths, 10)
    print(f'libcurl HTTP/1.1, HTTP/2 and HTTP/3 passed {len(protocols) * len(lengths)} echoes in parallel on one listener, reuse and shutdown', flush=True)
