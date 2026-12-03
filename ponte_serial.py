"""
Ponte USB  ESP32  <->  sistema (app.py)
Para quando o ESP32 NÃO consegue entrar na rede (ex.: Wi-Fi da escola).

O ESP32 fica ligado no computador pelo cabo USB. Ele escreve pedidos na
serial em linhas que começam com ">>"; esta ponte repassa cada pedido para
o app.py (http://127.0.0.1:5000 — no mesmo computador, sem internet) e
devolve a resposta numa linha que começa com "<<". Todo o resto que o ESP32
escreve no Serial é só mostrado aqui na tela.

Uso (com o .venv ativado, dentro da pasta SA-FABIANO):
    pip install pyserial
    python ponte_serial.py            -> acha a porta COM sozinho
    python ponte_serial.py COM5       -> porta escolhida

Rode o app.py em OUTRO terminal. Feche o Monitor Serial da IDE do Arduino
(só um programa pode usar a porta COM de cada vez).
"""
import json, os, sys, time, urllib.request, urllib.error

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    sys.exit("Falta a biblioteca pyserial. Rode:  pip install pyserial")

SERVIDOR = os.environ.get("SERVIDOR", "http://127.0.0.1:5000")
TOKEN    = os.environ.get("HARDWARE_TOKEN", "luizfabiano-hw-token")
BAUD     = 115200
ROTAS_PERMITIDAS = {"/api/hw/cracha", "/api/hw/porta", "/api/hw/heartbeat",
                    "/api/hw/autorizados", "/api/alarme_trigger"}


def achar_porta():
    portas = list(list_ports.comports())
    if not portas:
        sys.exit("Nenhuma porta COM encontrada. O ESP32 está ligado no USB? "
                 "(Pode faltar o driver CP210x ou CH340.)")
    chips = ("CP210", "CH340", "CH910", "USB-SERIAL", "USB SERIAL", "UART", "ESP32")
    for p in portas:
        txt = f"{p.description} {p.manufacturer or ''}".upper()
        if any(c in txt for c in chips):
            return p.device
    print("Portas encontradas:", ", ".join(f"{p.device} ({p.description})" for p in portas))
    return portas[0].device


def repassar(rota, dados):
    """Envia o pedido ao app.py. Retorna (codigo_http, json_resposta)."""
    if rota not in ROTAS_PERMITIDAS:
        return 400, {"ok": False, "msg": "rota não permitida"}
    req = urllib.request.Request(
        SERVIDOR + rota, data=json.dumps(dados).encode(), method="POST",
        headers={"Content-Type": "application/json", "X-Device-Token": TOKEN})
    try:
        with urllib.request.urlopen(req, timeout=3) as r:
            return r.status, json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        try:    corpo = json.loads(e.read() or b"{}")
        except: corpo = {}
        return e.code, corpo
    except Exception as e:
        print(f"  [ponte] app.py não respondeu ({e.__class__.__name__}). Ele está rodando?")
        return -1, {}


def main():
    porta = sys.argv[1] if len(sys.argv) > 1 else achar_porta()
    print(f"Ponte USB: {porta} @ {BAUD}  ->  {SERVIDOR}")
    while True:
        try:
            with serial.Serial(porta, BAUD, timeout=1) as esp:
                print("Conectado ao ESP32. (Ctrl+C para sair)\n")
                while True:
                    linha = esp.readline().decode("utf-8", errors="replace").strip()
                    if not linha:
                        continue
                    if not linha.startswith(">>"):
                        print(f"[ESP32] {linha}")
                        continue
                    try:
                        pedido = json.loads(linha[2:])
                    except json.JSONDecodeError:
                        print(f"[ponte] pedido ilegível: {linha}")
                        continue
                    rota = pedido.get("rota", "")
                    codigo, resp = repassar(rota, pedido.get("dados", {}))
                    resposta = {"id": pedido.get("id"), "codigo": codigo, "resp": resp}
                    esp.write(("<<" + json.dumps(resposta, ensure_ascii=True) + "\n").encode())
                    if rota != "/api/hw/heartbeat":
                        print(f"  [ponte] {rota} -> {codigo} {json.dumps(resp, ensure_ascii=False)}")
        except serial.SerialException as e:
            print(f"[ponte] Porta {porta} indisponível ({e}). "
                  "Monitor Serial aberto? Cabo solto? Tentando de novo em 3 s...")
            time.sleep(3)
        except KeyboardInterrupt:
            print("\nPonte encerrada.")
            return


if __name__ == "__main__":
    main()
