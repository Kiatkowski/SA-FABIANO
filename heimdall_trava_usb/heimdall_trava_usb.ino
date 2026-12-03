// Heimdall — Trava com servo + RC522, integrada ao sistema PELO CABO USB.
// Versao para quando o ESP32 nao consegue usar a rede (ex.: Wi-Fi da escola).
//
// Como funciona:
//   ESP32 --(USB/Serial)--> ponte_serial.py --(127.0.0.1)--> app.py --> luizfabiano.db
//   - Cada cracha lido vai para o servidor, que decide se libera e GRAVA no banco.
//   - Depois de mover o servo, o ESP32 confirma o estado (gravado no banco).
//   - A cada 30 s envia um "sinal de vida" (heartbeat).
//   - Se o PC/ponte estiver desligado, usa a ultima lista de crachas liberados
//     (salva na flash) e guarda os eventos numa fila; quando volta, envia tudo.
//
// No computador (dois terminais, com o .venv ativado):
//   1) python app.py
//   2) python ponte_serial.py          (feche o Monitor Serial da IDE antes!)
//   As mensagens do ESP32 aparecem no terminal da ponte.
//
// Protocolo na Serial (115200):
//   ESP32 -> PC : >>{"id":1,"rota":"/api/hw/cracha","dados":{...}}
//   PC -> ESP32 : <<{"id":1,"codigo":200,"resp":{...}}
//   Qualquer outra linha e so mensagem de depuracao.
//
// Bibliotecas (Gerenciador de Bibliotecas):
//   - MFRC522     (GithubCommunity)
//   - ESP32Servo  (versao mais recente)
//   - ArduinoJson (Benoit Blanchon, versao 7.x)
//   Preferences ja vem com a placa ESP32.
//
// Ligacao do RC522 (ESP32). O RC522 e 3,3 V: NUNCA ligue o 3.3V dele no 5V.
//   RC522 SDA -> GPIO 5      RC522 SCK  -> GPIO 18
//   RC522 MOSI -> GPIO 23    RC522 MISO -> GPIO 19
//   RC522 RST -> GPIO 21     RC522 3.3V -> 3V3      RC522 GND -> GND
//
// Ligacao do servo:
//   sinal (laranja/amarelo) -> GPIO 13
//   vermelho (+)            -> 5V (pino VIN/5V da placa)
//   marrom/preto (-)        -> GND (o mesmo GND do ESP32)
//   Se o Serial mostrar "QUEDA DE TENSAO", ligue um capacitor de 470 uF entre
//   o + e o - do servo e/ou alimente o servo por outra fonte de 5 V (GND em comum).

#include <SPI.h>
#include <MFRC522.h>
#include <ESP32Servo.h>
#include <esp_system.h>
#include <Preferences.h>
#include <ArduinoJson.h>

// ═══════════════ CONFIGURACAO — ALTERE AQUI ═══════════════
// (Sem Wi-Fi: o endereco do servidor e o token ficam no ponte_serial.py)
const char* DISPOSITIVO = "gaveta-01";       // nome que aparece no painel
const char* FIRMWARE    = "heimdall-usb-1.1.0";

// Crachas que SEMPRE destravam, mesmo sem rede e sem lista salva
// (ex.: cracha mestre da coordenacao). Pode deixar vazio: {}
const char* CRACHAS_EMERGENCIA[] = {
  "AA:BB:CC:DD",   // troque pelo UID do cracha mestre
};
const uint8_t NUM_EMERGENCIA = sizeof(CRACHAS_EMERGENCIA) / sizeof(CRACHAS_EMERGENCIA[0]);
// ═══════════════════════════════════════════════════════════

const uint8_t PINO_SCK   = 18;
const uint8_t PINO_MISO  = 19;
const uint8_t PINO_MOSI  = 23;
const uint8_t PINO_SS    = 5;
const uint8_t PINO_RST   = 21;
const uint8_t PINO_SERVO = 13;
const uint8_t PINO_LED   = 2;    // LED da propria placa: aceso = destravado

const int ANGULO_TRAVADA    = 0;
const int ANGULO_DESTRAVADA = 90;

// O servo anda em passos pequenos em vez de saltar: reduz o pico de corrente.
const int PASSO_GRAUS = 3;
const unsigned long PAUSA_PASSO_MS = 15;   // 90 graus levam cerca de meio segundo

// Depois de acionar, o cracha so vale de novo depois de ficar LONGE do leitor
// por este tempo. Deixar o cracha parado em cima do leitor nao aciona nada.
const unsigned long TEMPO_PARA_REARMAR = 2500;
const unsigned long INTERVALO_LEITURA  = 100;

// Comunicacao com o servidor (via ponte USB)
const uint16_t      TIMEOUT_PONTE_MS       = 3500;
const unsigned long INTERVALO_HEARTBEAT    = 30000;   // 30 s
const unsigned long INTERVALO_SYNC_LISTA   = 300000;  // 5 min
const unsigned long INTERVALO_RECONEXAO    = 10000;   // sem ponte: tenta de novo a cada 10 s
const uint8_t       TAMANHO_FILA           = 30;

// true = mostra no Serial quando a leitura da tag falha e volta (ajuda a achar problemas)
const bool DEPURAR = true;

MFRC522 leitor(PINO_SS, PINO_RST);
Servo servo;
Preferences memoria;

bool destravada = false;
int anguloAtual = ANGULO_TRAVADA;
bool prontoParaAcionar = false;   // comeca desarmado: um cracha ja no leitor ao ligar nao aciona
unsigned long ultimoSinal = 0;
unsigned long ultimaLeitura = 0;

unsigned long ultimoHeartbeat = 0;
unsigned long ultimoSync = 0;
unsigned long ultimaTentativaPonte = 0;
bool ponteOk = false;              // a ponte respondeu no ultimo pedido?
uint32_t proximoId = 1;
bool inicioInformado = false;      // motivo do reinicio ja foi enviado?
String listaLiberados = "";        // "AA:BB:CC:DD,11:22:33:44,..." (copia local)

// ── Fila de eventos que aconteceram sem rede ──────────────
enum TipoEvento : uint8_t { EV_CRACHA, EV_PORTA };
struct Evento {
  TipoEvento tipo;
  String uid;
  String estado;      // EV_PORTA: travada/destravada | EV_CRACHA: acao
  bool autorizado;
  unsigned long quando;  // millis() do momento
};
Evento fila[TAMANHO_FILA];
uint8_t filaInicio = 0, filaQtd = 0;

void enfileirar(TipoEvento tipo, const String &uid, const String &estado, bool autorizado) {
  if (filaQtd == TAMANHO_FILA) {           // cheia: descarta o mais antigo
    filaInicio = (filaInicio + 1) % TAMANHO_FILA;
    filaQtd--;
    Serial.println("  (fila cheia: evento mais antigo descartado)");
  }
  uint8_t pos = (filaInicio + filaQtd) % TAMANHO_FILA;
  fila[pos] = { tipo, uid, estado, autorizado, millis() };
  filaQtd++;
  Serial.printf("  (sem rede: evento guardado, %u na fila)\n", filaQtd);
}

const char* motivoDoReinicio() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "ligou na energia (normal)";
    case ESP_RST_EXT:       return "botao EN (normal)";
    case ESP_RST_SW:        return "reinicio por software";
    case ESP_RST_PANIC:     return "ERRO no programa (panic)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:       return "watchdog (programa travou)";
    case ESP_RST_BROWNOUT:  return "QUEDA DE TENSAO (brownout)";
    default:                return "outro motivo";
  }
}

String uidParaTexto(MFRC522::Uid &u) {
  String s = "";
  for (byte i = 0; i < u.size; i++) {
    if (i > 0) s += ":";
    if (u.uidByte[i] < 0x10) s += "0";
    s += String(u.uidByte[i], HEX);
  }
  s.toUpperCase();
  return s;
}

// ═══════════════ COMUNICACAO PELA SERIAL (ponte USB) ═══════════════
// Com a ponte respondendo, sempre tenta. Sem ela, so tenta a cada 10 s
// (assim o cracha nao fica esperando o tempo limite toda vez).
bool podeTentar() {
  if (ponteOk) return true;
  if (millis() - ultimaTentativaPonte >= INTERVALO_RECONEXAO) {
    ultimaTentativaPonte = millis();
    return true;
  }
  return false;
}
bool online() { return ponteOk; }

// Manda um pedido para a ponte e espera a resposta com o mesmo id.
// Retorna o codigo HTTP (200 = ok; <=0 = sem ponte/servidor).
int postJson(const char* caminho, JsonDocument &corpo, JsonDocument *resposta) {
  if (!podeTentar()) return -1;
  corpo["dispositivo"] = DISPOSITIVO;
  uint32_t id = proximoId++;
  JsonDocument pedido;
  pedido["id"] = id;
  pedido["rota"] = caminho;
  pedido["dados"] = corpo;
  while (Serial.available()) Serial.read();      // descarta lixo antigo
  Serial.print(">>");
  serializeJson(pedido, Serial);
  Serial.println();

  unsigned long ini = millis();
  while (millis() - ini < TIMEOUT_PONTE_MS) {
    if (!Serial.available()) { delay(2); continue; }
    String linha = Serial.readStringUntil('\n');
    linha.trim();
    if (!linha.startsWith("<<")) continue;
    JsonDocument r;
    if (deserializeJson(r, linha.substring(2))) continue;
    if ((r["id"] | 0UL) != id) continue;          // resposta de outro pedido
    ponteOk = true;
    int codigo = r["codigo"] | -1;
    if (codigo == 200 && resposta != nullptr) resposta->set(r["resp"]);
    else if (codigo == 401) Serial.println("  SERVIDOR RECUSOU O TOKEN: confira HARDWARE_TOKEN.");
    else if (codigo <= 0)   Serial.println("  Ponte ok, mas o app.py nao respondeu. Ele esta rodando?");
    return codigo;
  }
  if (ponteOk) Serial.println("  Sem resposta da ponte USB: modo OFFLINE (lista salva).");
  ponteOk = false;
  ultimaTentativaPonte = millis();
  return -1;
}

// ═══════════════ LISTA LOCAL DE CRACHAS ═══════════════
bool naLista(const String &lista, const String &uid) {
  // procura ",UID," dentro de ",lista," para nao casar pedaco de outro UID
  String l = "," + lista + ",";
  return l.indexOf("," + uid + ",") >= 0;
}

bool autorizadoLocal(const String &uid) {
  for (uint8_t i = 0; i < NUM_EMERGENCIA; i++) {
    if (uid.equalsIgnoreCase(CRACHAS_EMERGENCIA[i])) return true;
  }
  return naLista(listaLiberados, uid);
}

void sincronizarLista() {
  JsonDocument req, resp;
  if (postJson("/api/hw/autorizados", req, &resp) != 200) return;
  String nova = "";
  for (JsonVariant v : resp["uids"].as<JsonArray>()) {
    if (nova.length()) nova += ",";
    nova += v.as<String>();
  }
  if (nova != listaLiberados) {
    listaLiberados = nova;
    memoria.putString("uids", listaLiberados);   // sobrevive a reinicio
  }
  Serial.printf("Lista de crachas liberados atualizada (%d).\n",
                (int)resp["uids"].as<JsonArray>().size());
}

// ═══════════════ ENVIO DE EVENTOS ═══════════════
// Confirma ao servidor o estado fisico da trava (ou guarda na fila).
void informarPorta(const String &uid) {
  String estado = destravada ? "destravada" : "travada";
  JsonDocument req;
  req["estado"] = estado;
  req["uid"] = uid;
  if (postJson("/api/hw/porta", req, nullptr) != 200) {
    enfileirar(EV_PORTA, uid, estado, true);
  }
}

// Envia ate 5 eventos guardados por vez (para nao travar o loop).
void esvaziarFila() {
  uint8_t enviados = 0;
  while (filaQtd > 0 && ponteOk && enviados < 5) {
    Evento &e = fila[filaInicio];
    JsonDocument req;
    req["uid"] = e.uid;
    req["atraso_s"] = (millis() - e.quando) / 1000;
    const char* rota;
    if (e.tipo == EV_PORTA) {
      rota = "/api/hw/porta";
      req["estado"] = e.estado;
    } else {
      rota = "/api/hw/cracha";
      req["autorizado_local"] = e.autorizado;
      req["acao_local"] = e.estado;
    }
    int c = postJson(rota, req, nullptr);
    if (c != 200 && c != 400) break;     // falhou: tenta de novo depois (400 = evento invalido, descarta)
    filaInicio = (filaInicio + 1) % TAMANHO_FILA;
    filaQtd--;
    enviados++;
  }
  if (enviados) Serial.printf("Fila: %u evento(s) enviados, %u restantes.\n", enviados, filaQtd);
}

void enviarHeartbeat() {
  JsonDocument req, resp;
  req["travada"] = !destravada;
  req["firmware"] = FIRMWARE;
  if (!inicioInformado) req["motivo_reinicio"] = motivoDoReinicio();
  if (postJson("/api/hw/heartbeat", req, &resp) == 200) inicioInformado = true;
}

// ═══════════════ LEITOR RC522 ═══════════════
bool respondeCartao() {
  byte atqa[2];
  byte tam = sizeof(atqa);
  MFRC522::StatusCode st = leitor.PICC_WakeupA(atqa, &tam);
  return (st == MFRC522::STATUS_OK || st == MFRC522::STATUS_COLLISION);
}

// Acorda -> seleciona -> manda "parar": assim uma tag parada no leitor
// continua sendo vista a cada leitura.
bool lerTag(String &uid) {
  bool achou = respondeCartao();
  if (!achou) {
    // Tag "meio acordada" nao responde; religar o campo reinicia a tag.
    leitor.PCD_AntennaOff();
    delay(5);
    leitor.PCD_AntennaOn();
    delay(10);
    achou = respondeCartao();
  }
  if (!achou) return false;
  if (!leitor.PICC_ReadCardSerial()) return false;
  uid = uidParaTexto(leitor.uid);
  leitor.PICC_HaltA();
  return true;
}

// Move o servo aos poucos ate o angulo de destino.
void moverSuave(int destino) {
  while (anguloAtual != destino) {
    if (destino > anguloAtual) {
      anguloAtual += PASSO_GRAUS;
      if (anguloAtual > destino) anguloAtual = destino;
    } else {
      anguloAtual -= PASSO_GRAUS;
      if (anguloAtual < destino) anguloAtual = destino;
    }
    servo.write(anguloAtual);
    delay(PAUSA_PASSO_MS);
  }
}

// Chamada UMA vez por aproximacao.
void tratarCracha(const String &uid) {
  Serial.print("Cracha lido, UID ");
  Serial.println(uid);

  bool autorizado = false;
  bool decidiuOnline = false;

  // 1) Pergunta ao servidor (ele grava a leitura no banco)
  JsonDocument req, resp;
  req["uid"] = uid;
  req["travada"] = !destravada;
  if (postJson("/api/hw/cracha", req, &resp) == 200 && resp["ok"] == true) {
    decidiuOnline = true;
    autorizado = resp["autorizado"] | false;
    const char* nome = resp["nome"] | "";
    if (strlen(nome)) Serial.printf("  Servidor: %s\n", nome);
    if (!autorizado) Serial.printf("  Motivo: %s\n", (const char*)(resp["motivo"] | ""));
  }

  // 2) Sem resposta: decide pela lista salva e guarda o evento para enviar depois
  if (!decidiuOnline) {
    autorizado = autorizadoLocal(uid);
    Serial.println("  (OFFLINE: decisao pela lista salva no ESP32)");
    String acao = !autorizado ? "negado" : (destravada ? "travar" : "destravar");
    enfileirar(EV_CRACHA, uid, acao, autorizado);
  }

  if (!autorizado) {
    Serial.println("  -> NEGADO: cracha nao autorizado");
    return;
  }

  destravada = !destravada;
  digitalWrite(PINO_LED, destravada ? HIGH : LOW);
  Serial.println(destravada ? "  -> DESTRAVANDO..." : "  -> TRAVANDO...");
  moverSuave(destravada ? ANGULO_DESTRAVADA : ANGULO_TRAVADA);
  Serial.println(destravada ? "  -> PORTA DESTRAVADA" : "  -> PORTA TRAVADA");

  // 3) Confirma o estado fisico (grava em eventos_porta)
  informarPorta(uid);
}

void setup() {
  Serial.begin(115200);
  Serial.setTimeout(200);
  delay(200);
  pinMode(PINO_LED, OUTPUT);

  Serial.println();
  Serial.print("Motivo do reinicio: ");
  Serial.println(motivoDoReinicio());
  if (esp_reset_reason() == ESP_RST_BROWNOUT) {
    Serial.println("  ATENCAO: a placa caiu por falta de energia. O servo puxa corrente demais");
    Serial.println("  para esta alimentacao. Veja o comentario no topo do arquivo.");
  }

  servo.attach(PINO_SERVO, 500, 2400);
  servo.write(ANGULO_TRAVADA);   // comeca sempre travada
  anguloAtual = ANGULO_TRAVADA;

  SPI.begin(PINO_SCK, PINO_MISO, PINO_MOSI, PINO_SS);
  leitor.PCD_Init();
  leitor.PCD_SetAntennaGain(MFRC522::RxGain_max);
  delay(50);

  byte versao = leitor.PCD_ReadRegister(MFRC522::VersionReg);
  Serial.print("Versao do RC522: 0x");
  Serial.println(versao, HEX);
  if (versao == 0x00 || versao == 0xFF) {
    Serial.println("ERRO: o RC522 nao responde. Confira 3.3V, GND, SDA, SCK, MOSI, MISO e RST.");
  }

  // Lista salva na flash (para funcionar mesmo se o servidor estiver fora)
  memoria.begin("heimdall", false);
  listaLiberados = memoria.getString("uids", "");

  delay(1500);            // tempo para a ponte abrir a porta depois do reset
  enviarHeartbeat();
  if (online()) {
    sincronizarLista();
    informarPorta("");    // registra que iniciou travada
  } else {
    Serial.println("Ponte USB nao respondeu: modo OFFLINE (lista salva). Tentarei de novo.");
  }
  ultimoHeartbeat = ultimoSync = millis();

  Serial.println("Porta TRAVADA. Afaste o cracha e aguarde uns 3 s para armar.");
}

void loop() {
  unsigned long agora = millis();

  // ── Comunicacao com o PC (rapida quando nao ha nada a fazer) ──
  if (!online() && agora - ultimaTentativaPonte >= INTERVALO_RECONEXAO) {
    enviarHeartbeat();                     // testa se a ponte voltou
    if (online()) sincronizarLista();
    ultimoHeartbeat = millis();
  }
  if (online()) {
    if (filaQtd > 0) esvaziarFila();
    if (agora - ultimoHeartbeat > INTERVALO_HEARTBEAT) {
      ultimoHeartbeat = agora;
      enviarHeartbeat();
    }
    if (agora - ultimoSync > INTERVALO_SYNC_LISTA) {
      ultimoSync = agora;
      sincronizarLista();
    }
  }

  // ── Leitura do cracha ──
  agora = millis();
  if (agora - ultimaLeitura < INTERVALO_LEITURA) return;
  ultimaLeitura = agora;

  String uid;
  if (lerTag(uid)) {
    if (DEPURAR && ultimoSinal != 0 && (agora - ultimoSinal) > 500) {
      Serial.print("  (a leitura ficou ");
      Serial.print(agora - ultimoSinal);
      Serial.println(" ms sem ver a tag e voltou)");
    }
    ultimoSinal = agora;

    if (prontoParaAcionar) {
      prontoParaAcionar = false;
      tratarCracha(uid);
      ultimoSinal = millis();   // a movimentacao do servo e a ponte levam tempo
    }
  } else if (!prontoParaAcionar && (agora - ultimoSinal) > TEMPO_PARA_REARMAR) {
    // Cracha longe do leitor por tempo suficiente: a proxima aproximacao vale
    prontoParaAcionar = true;
    Serial.println("Pronto: aproxime o cracha.");
  }
}
