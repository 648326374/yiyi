import contextlib
import hashlib
import json
import os
import pathlib
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
from collections import defaultdict
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from pdf_merge_cases import create_pdf, inspect, object_record, stream


def make_pdf(path):
    create_pdf(path, [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Count 2 /Kids [3 0 R 4 0 R] /MediaBox [0 0 300 220] "
        b"/Resources << /Font << /F1 7 0 R >> >> >>",
        b"<< /Type /Page /Parent 2 0 R /Contents 5 0 R /Annots [8 0 R] >>",
        b"<< /Type /Page /Parent 2 0 R /Contents 6 0 R >>",
        stream(b"q 0.93 0.93 0.93 rg 0.70 0.70 0.70 RG "
               b"18 210 m 282 210 l 285 210 288 207 288 204 c 288 161 l 288 158 285 155 282 155 c "
               b"18 155 l 15 155 12 158 12 161 c 12 204 l 12 207 15 210 18 210 c h B Q "
               b"BT /F1 16 Tf 24 190 Td (First page) Tj ET"),
        stream(b"BT /F1 16 Tf 24 190 Td (Second page) Tj ET"),
        b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
        b"<< /Type /Annot /Subtype /Link /Rect [24 32 70 50] /Dest [4 0 R /Fit] /P 3 0 R >>",
    ])
    return path.read_bytes()


def check_export(executable, qpdf, root, environment):
    worker = pathlib.Path(executable).resolve().with_name("yiyi_pdf_worker.exe")
    request = root / "worker-request.json"
    response = root / "worker-response.json"

    def invoke(source, action, **fields):
        request.write_text(json.dumps({"action": action, "source": str(source), **fields}), encoding="utf-8")
        subprocess.run([worker, request, response], check=True, capture_output=True, env=environment, timeout=8)
        result = json.loads(response.read_text(encoding="utf-8"))
        assert "error" not in result, result
        return result

    for name, expected in (("完整译稿.pdf", ("第一页", "第二页")), ("部分译稿.pdf", ("第一页", "Second page")),
                           ("校验失败译稿.pdf", ("第一页", "Second page")), ("主动保留原文.pdf", ("第一页", "Second page"))):
        output = root / name
        manifest = invoke(output, "info")
        assert manifest["pageCount"] == 2
        for page, text in enumerate(expected):
            actual = invoke(output, "extractPageInput", document=manifest, page=page)["text"]
            assert actual.strip() == text, actual
        pdf = inspect(qpdf, output, environment)
        first = object_record(pdf, pdf["pages"][0]["object"])["value"]
        link = object_record(pdf, first["/Annots"][0])["value"]
        assert link["/Subtype"] == "/Link" and link["/Dest"][0] == pdf["pages"][1]["object"]

    report = (root / "部分译稿.pdf.issues.txt").read_text(encoding="utf-8-sig")
    assert "第 2 页" in report and "原文已修改" in report
    report = (root / "校验失败译稿.pdf.issues.txt").read_text(encoding="utf-8-sig")
    assert "第 2 页" in report and "译文数字与原文不一致" in report
    assert not (root / "主动保留原文.pdf.issues.txt").exists()


def main(executable, output_root, qpdf):
    seen = []
    requests = []
    response_requests = defaultdict(list)
    lock = threading.Lock()

    class Handler(BaseHTTPRequestHandler):
        def do_POST(self):
            request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            if self.path.endswith("/responses"):
                self.respond(request)
                return
            source = request["messages"][-1]["content"]
            with lock:
                seen.append(source)
                requests.append((time.monotonic(), request["messages"][0]["content"]))
                count = seen.count(source)
            if source == "Second page" and count == 1:
                time.sleep(2)
            results = {"First page": "第一页" if count == 1 else "<|im_start|>", "Second page": "第二页"}
            response = json.dumps({"choices": [{"message": {"content": results[source]}, "finish_reason": "stop"}]}).encode()
            try:
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(response)))
                self.end_headers()
                self.wfile.write(response)
                if source == "First page" and count == 5:
                    self.wfile.flush()
                    (root / "retry-sent").touch()
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                pass

        def respond(self, request):
            source = request["input"][0]["content"][0]["text"]
            scenario = self.path.split("/")[1]
            with lock:
                entries = response_requests[scenario]
                entries.append(source)
                count = entries.count(source)
            if scenario == "auth" and source != "Second page":
                if count == 1 or (source == "Additional failure 1" and count == 2):
                    self.send_error(401)
                    return
                if source == "Additional failure 3" and count == 2:
                    (root / "block-retry-sent").touch()
                    time.sleep(2)
            if scenario == "recover" and source == "First page" and count == 2:
                self.send_error(504)
                return
            output = []
            empty = source == "First page" and ((scenario == "recover" and count == 1) or (scenario == "defer" and count <= 3))
            if scenario == "defer" and source == "First page" and count == 4:
                assert "Simplified Chinese" in request["instructions"] and "Reference source: " in request["instructions"]
            if not empty:
                translation = {"First page": "第一页", "Second page": "第二页"}.get(source, "已补译")
                output = [{"type": "message", "role": "assistant",
                           "content": [{"type": "output_text", "text": translation}]}]
            event = {"type": "response.completed", "response": {"status": "completed", "output": output}}
            body = f"data: {json.dumps(event, ensure_ascii=False)}\n\n".encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                pass

        def log_message(self, *_):
            pass

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server, tempfile.TemporaryDirectory(
        dir=output_root, prefix="pdf-workflow-"
    ) as directory:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            root = pathlib.Path(directory).resolve()
            source = root / "PDF 测试.pdf"
            original = make_pdf(source)
            profile = root / "profile"
            digest = hashlib.sha256(original).hexdigest()
            legacy_cache = profile / "legacy" / "pdf-tasks"
            legacy_cache.mkdir(parents=True)
            (legacy_cache / f"{digest}.json").write_text(json.dumps({
                "version": 1, "hash": digest,
                "translations": [{"id": "p0-b0", "source": "First page", "translation": "旧版第一页"}],
            }), encoding="utf-8")
            system = pathlib.Path(os.environ["SystemRoot"])
            environment = {**os.environ, "PATH": f"{system / 'System32'};{system}"}
            subprocess.run(
                [executable, source, profile, f"http://127.0.0.1:{server.server_port}"],
                check=True,
                env=environment,
                timeout=25,
            )
            assert source.read_bytes() == original
            assert (root / "源文件硬链接.pdf").read_bytes() == original
            check_export(executable, qpdf, root, environment)
            assert seen == ["First page", "Second page", "Second page", "First page", "First page", "First page", "First page"], seen
            assert 'Document opening for topic context' in requests[0][1] and '["First page"]' in requests[2][1]
            assert [json.loads(prompt.split("Reference source: ", 1)[1].split(" A previous response", 1)[0])
                    for _, prompt in requests] == [{"after": "Second page"}, {"before": "First page"},
                    {"before": "First page"}] + [{"after": "Second page"}] * 4
            for _, prompt in requests[3:]:
                assert "one table cell" in prompt and 'Inherited column heading' in prompt, prompt
            assert "previous response failed validation" not in requests[3][1]
            assert "previous response failed validation" in requests[4][1] and "previous response failed validation" in requests[5][1]
            assert requests[4][0] - requests[3][0] >= 0.95
            assert requests[5][0] - requests[4][0] >= 1.95
            assert response_requests == {
                "recover": ["First page"] * 3 + ["Second page"],
                "defer": ["First page"] * 3 + ["Second page", "First page"],
                "auth": ["First page", "Additional failure 1", "Additional failure 2", "Additional failure 3", "Second page",
                         "Additional failure 1", "Additional failure 2", "Additional failure 3",
                         "First page", "Additional failure 1", "Additional failure 3"],
                "page-failure": ["Second page"],
            }
            with contextlib.closing(sqlite3.connect(profile / "pdf-tasks" / f"{digest}.sqlite")) as db:
                metadata = db.execute("SELECT data FROM metadata WHERE id=1").fetchone()[0]
            assert b"fixture-secret" not in metadata
        finally:
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    main(*sys.argv[1:])
