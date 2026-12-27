"""Run libcurl with strict protocol selection, certificate checks and no proxy."""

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


def check_curl(work, app):
    for version, force in [(CurlHttpVersion.V2_0, CurlHttpVersion.V2_PRIOR_KNOWLEDGE), (CurlHttpVersion.V3, CurlHttpVersion.V3ONLY)]:
        env = dict(os.environ, JVAV_TEST_RETRY='1')
        for key in ('JVAV_TEST_PEER', 'JVAV_H3_MODES', 'JVAV_TEST_H3SPEC', 'JVAV_TEST_AIO'):
            env.pop(key, None)
        with subprocess.Popen([app], cwd=work, env=env, stdout=subprocess.PIPE, text=True) as server:
            curl = Curl()
            try:
                port = int(server.stdout.readline())
                base = f'https://127.0.0.1:{port}'
                identity = None
                for index, length in enumerate((1, 16384, 65536, 100000)):
                    data = bytes((i + index) % 251 for i in range(length))
                    connected, current = transfer(curl, work, base + '/echo', version, force, data)
                    if index == 0:
                        assert connected == 1
                        identity = current
                    else:
                        assert connected == 0 and identity == current
                assert transfer(curl, work, base + '/stop', version, force, None) == (0, identity)
                assert server.wait(timeout=15) == 0
                print(f'libcurl {version.name} passed CA verification, five exchanges and connection reuse', flush=True)
            finally:
                curl.close()
                if server.poll() is None:
                    server.terminate()
