import json, subprocess, sys
p = subprocess.Popen([sys.argv[1], "lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
def send(obj):
    b = json.dumps(obj).encode()
    p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(b) + b); p.stdin.flush()
def read():
    n = 0
    while True:
        line = p.stdout.readline().decode().strip()
        if not line: break
        if line.startswith("Content-Length:"): n = int(line.split(":")[1])
    return json.loads(p.stdout.read(n))
uri = "file:///tmp/yen_lsp_demo.yen"
send({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}); print("init:", read()["result"]["capabilities"])
bad = 'func area(w: float, h: float) -> float {\n    return w * h;\n}\nlet x: int = "oops";\nprint area(2.0, 3.0);\n'
send({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":uri,"text":bad,"version":1}}})
d = read(); print("diagnostics:", [(x["range"]["start"]["line"], x["message"]) for x in d["params"]["diagnostics"]])
good = bad.replace('let x: int = "oops";', 'let x: int = 4;')
send({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":uri,"version":2},"contentChanges":[{"text":good}]}})
d = read(); print("after fix:", d["params"]["diagnostics"])
send({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":uri,"version":3},"contentChanges":[{"text":"let y = (1 + ;\n"}]}})
d = read(); print("parse error:", [(x["range"]["start"]["line"], x["message"]) for x in d["params"]["diagnostics"]][:1])
send({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":uri,"version":4},"contentChanges":[{"text":good}]}}); read()
send({"jsonrpc":"2.0","id":2,"method":"textDocument/completion","params":{"textDocument":{"uri":uri},"position":{"line":4,"character":3}}})
items = [i["label"] for i in read()["result"]["items"]]; print("completion has area/x/json_parse:", "area" in items, "x" in items, "json_parse" in items)
send({"jsonrpc":"2.0","id":3,"method":"textDocument/definition","params":{"textDocument":{"uri":uri},"position":{"line":4,"character":8}}})
print("definition:", read()["result"]["range"]["start"])
send({"jsonrpc":"2.0","id":5,"method":"textDocument/hover","params":{"textDocument":{"uri":uri},"position":{"line":4,"character":8}}})
print("hover:", read()["result"]["contents"]["value"].replace("\n", " | "))
send({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":uri,"version":5},"contentChanges":[{"text":"func half(n) { return n / 2.0; }\nlet total = half(7);\nprint total;\n"}]}}); read()
send({"jsonrpc":"2.0","id":6,"method":"textDocument/hover","params":{"textDocument":{"uri":uri},"position":{"line":2,"character":8}}})
print("hover var:", read()["result"]["contents"]["value"].replace("\n", " | "))
send({"jsonrpc":"2.0","id":7,"method":"textDocument/hover","params":{"textDocument":{"uri":uri},"position":{"line":1,"character":14}}})
print("hover fn:", read()["result"]["contents"]["value"].replace("\n", " | "))
send({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":uri,"version":6},"contentChanges":[{"text":"let count = 2;\nprint count + 1;\nprint \"n=${count}\";\n// count in a comment\nprint \"count\";\n"}]}}); read()
send({"jsonrpc":"2.0","id":8,"method":"textDocument/references","params":{"textDocument":{"uri":uri},"position":{"line":0,"character":5},"context":{"includeDeclaration":True}}})
print("references:", sorted((r["range"]["start"]["line"], r["range"]["start"]["character"]) for r in read()["result"]))
send({"jsonrpc":"2.0","id":9,"method":"textDocument/rename","params":{"textDocument":{"uri":uri},"position":{"line":1,"character":7},"newName":"total"}})
edits = read()["result"]["changes"][uri]
print("rename edits:", len(edits), all(e["newText"] == "total" for e in edits))
scoped = 'func a(x) {\n    let n = x + 1;\n    return n;\n}\nfunc b() {\n    let n = 5;\n    return n * 2;\n}\nlet total = 3;\nfunc c(total) { return total; }\nprint total + a(1) + b() + c(2);\n'
send({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":uri,"version":7},"contentChanges":[{"text":scoped}]}}); read()
send({"jsonrpc":"2.0","id":10,"method":"textDocument/rename","params":{"textDocument":{"uri":uri},"position":{"line":2,"character":12},"newName":"m"}})
print("scoped local:", sorted((e["range"]["start"]["line"], e["range"]["start"]["character"]) for e in read()["result"]["changes"][uri]))
send({"jsonrpc":"2.0","id":11,"method":"textDocument/references","params":{"textDocument":{"uri":uri},"position":{"line":10,"character":7},"context":{"includeDeclaration":True}}})
print("scoped global:", sorted((r["range"]["start"]["line"], r["range"]["start"]["character"]) for r in read()["result"]))
send({"jsonrpc":"2.0","id":4,"method":"shutdown"}); read()
send({"jsonrpc":"2.0","method":"exit"}); print("exit code:", p.wait())
