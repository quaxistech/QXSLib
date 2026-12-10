"""RSA interoperability fixture: OpenSSL CLI <-> QXSLib EVP.

Ключи генерируются только во временном закрытом каталоге. Реальные
API keys и пользовательские секреты не нужны. Пароль здесь публичный,
тестовый; production пароль нельзя передавать через argv.
"""
import os
import pathlib
import subprocess
import sys
import tempfile


def main():
    executable, openssl = map(os.path.abspath, sys.argv[1:3])
    with tempfile.TemporaryDirectory(prefix="qxs-crypto-") as temp:
        root = pathlib.Path(temp)
        os.chmod(root, 0o700)

        def run(*args):
            subprocess.run([openssl, *args], cwd=root, check=True,
                           capture_output=True, timeout=60)

        run("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", "private.pem")
        run("pkey", "-in", "private.pem", "-pubout", "-out", "public.pem")
        run("pkcs8", "-topk8", "-in", "private.pem", "-out", "encrypted.pem",
            "-v2", "aes-256-cbc", "-iter", "10000", "-passout", "pass:qxs-test-only")
        run("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:1024", "-out", "weak.pem")
        run("genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-out", "ec.pem")
        (root / "message.bin").write_bytes(b"api request\x00exact bytes\xff\n")
        pss = ["-sigopt", "rsa_padding_mode:pss", "-sigopt", "rsa_pss_saltlen:32", "-sigopt", "rsa_mgf1_md:sha256"]
        run("dgst", "-sha256", "-sign", "private.pem", "-out", "cli-pkcs.sig", "message.bin")
        run("dgst", "-sha256", "-sign", "private.pem", *pss, "-out", "cli-pss.sig", "message.bin")
        subprocess.run([executable, "--rsa", temp], check=True, timeout=60)
        run("dgst", "-sha256", "-verify", "public.pem", "-signature", "qxs-pkcs.sig", "message.bin")
        run("dgst", "-sha256", "-verify", "public.pem", *pss, "-signature", "qxs-pss.sig", "message.bin")
        print("RSA CLI interoperability: OK")


if __name__ == "__main__":
    main()
