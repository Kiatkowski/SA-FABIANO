-- ════════════════════════════════════════════════════════════
-- luizFabiano / Heimdall — schema completo do banco (SQLite)
-- Cria todas as tabelas, índices, configurações padrão e o admin.
--
-- Como usar (dentro da pasta SA-FABIANO):
--   python -c "import sqlite3;sqlite3.connect('luizfabiano.db').executescript(open('schema.sql',encoding='utf-8').read())"
-- ou no DB Browser for SQLite: Novo banco → aba "Executar SQL" → colar → ▶.
--
-- Pode rodar em um banco que já existe: nada é apagado (IF NOT EXISTS / OR IGNORE).
-- Login padrão: admin@luizfabiano.com / admin123456
-- ════════════════════════════════════════════════════════════

PRAGMA journal_mode = WAL;
PRAGMA foreign_keys = ON;

-- ── Administradores do painel ──────────────────────────────
CREATE TABLE IF NOT EXISTS admins(
    id          TEXT PRIMARY KEY,
    nome        TEXT NOT NULL,
    email       TEXT UNIQUE NOT NULL,
    senha_hash  TEXT NOT NULL,              -- PBKDF2-SHA256 (salt + hash em base64)
    nivel       INTEGER DEFAULT 1,          -- 1 = operador, 2 = administrador
    ativo       INTEGER DEFAULT 1,
    criado_em   TEXT
);

-- ── Pessoas (alunos, professores, técnicos) ────────────────
CREATE TABLE IF NOT EXISTS pessoas(
    id             TEXT PRIMARY KEY,
    nome           TEXT NOT NULL,
    matricula      TEXT UNIQUE NOT NULL,
    turma          TEXT,
    curso          TEXT,
    email          TEXT,
    telefone       TEXT,
    nivel_acesso   TEXT DEFAULT 'aluno',    -- aluno | professor | tecnico | admin
    foto_path      TEXT,
    face_encoding  TEXT,
    ativo          INTEGER DEFAULT 1,
    criado_em      TEXT,
    atualizado_em  TEXT,
    rfid_uid       TEXT                     -- UID do crachá, formato AA:BB:CC:DD
);
CREATE UNIQUE INDEX IF NOT EXISTS idx_pessoas_rfid ON pessoas(rfid_uid) WHERE rfid_uid IS NOT NULL;

-- ── Equipamentos ───────────────────────────────────────────
CREATE TABLE IF NOT EXISTS notebooks(
    id             TEXT PRIMARY KEY,
    patrimonio     TEXT UNIQUE NOT NULL,
    serial         TEXT,
    marca          TEXT,
    modelo         TEXT,
    processador    TEXT,
    ram            TEXT,
    armazenamento  TEXT,
    ano            INTEGER,
    condicao       TEXT DEFAULT 'bom',
    status         TEXT DEFAULT 'disponivel',   -- disponivel | emprestado | manutencao
    localizacao    TEXT DEFAULT 'laboratorio',
    qrcode_path    TEXT,
    observacoes    TEXT,
    ativo          INTEGER DEFAULT 1,
    criado_em      TEXT,
    atualizado_em  TEXT
);

-- ── Empréstimos ────────────────────────────────────────────
CREATE TABLE IF NOT EXISTS emprestimos(
    id                  TEXT PRIMARY KEY,
    notebook_id         TEXT NOT NULL,
    pessoa_id           TEXT NOT NULL,
    admin_id            TEXT,
    tipo                TEXT DEFAULT 'manual',
    status              TEXT DEFAULT 'ativo',   -- ativo | devolvido
    retirada_em         TEXT NOT NULL,
    devolucao_prevista  TEXT,
    devolucao_em        TEXT,
    observacoes         TEXT,
    ip_retirada         TEXT,
    FOREIGN KEY(notebook_id) REFERENCES notebooks(id),
    FOREIGN KEY(pessoa_id)   REFERENCES pessoas(id)
);
CREATE INDEX IF NOT EXISTS idx_emp_status ON emprestimos(status);

-- ── Logs gerais ────────────────────────────────────────────
CREATE TABLE IF NOT EXISTS logs(
    id           TEXT PRIMARY KEY,
    tipo         TEXT NOT NULL,
    descricao    TEXT,
    pessoa_id    TEXT,
    notebook_id  TEXT,
    admin_id     TEXT,
    ip           TEXT,
    dados_extra  TEXT,                      -- JSON
    criado_em    TEXT
);
CREATE INDEX IF NOT EXISTS idx_logs_tipo ON logs(tipo);

-- ── Alertas ────────────────────────────────────────────────
CREATE TABLE IF NOT EXISTS alertas(
    id             TEXT PRIMARY KEY,
    tipo           TEXT NOT NULL,
    descricao      TEXT,
    notebook_id    TEXT,
    pessoa_id      TEXT,
    resolvido      INTEGER DEFAULT 0,
    resolvido_por  TEXT,
    resolvido_em   TEXT,
    criado_em      TEXT
);

-- ── Configurações ──────────────────────────────────────────
CREATE TABLE IF NOT EXISTS configuracoes(
    chave          TEXT PRIMARY KEY,
    valor          TEXT,
    descricao      TEXT,
    atualizado_em  TEXT
);

-- ════════════ HARDWARE (ESP32 + RC522 + trava) ════════════

-- Cada ESP32 conectado (atualizado a cada heartbeat)
CREATE TABLE IF NOT EXISTS dispositivos(
    id               TEXT PRIMARY KEY,      -- nome do ESP32 (ex.: gaveta-01)
    ip               TEXT,
    rssi             INTEGER,               -- sinal Wi-Fi (NULL na versão USB)
    firmware         TEXT,
    travada          INTEGER,               -- 1 travada / 0 destravada
    motivo_reinicio  TEXT,
    ultimo_contato   TEXT,
    criado_em        TEXT
);

-- Toda leitura de crachá
CREATE TABLE IF NOT EXISTS acessos_rfid(
    id              TEXT PRIMARY KEY,
    uid             TEXT NOT NULL,
    pessoa_id       TEXT,
    dispositivo_id  TEXT,
    autorizado      INTEGER NOT NULL,       -- 1 liberado / 0 negado
    acao            TEXT,                   -- destravar | travar | negado
    motivo          TEXT,
    offline         INTEGER DEFAULT 0,      -- 1 = aconteceu sem conexão e foi enviado depois
    ip              TEXT,
    criado_em       TEXT NOT NULL,
    FOREIGN KEY(pessoa_id) REFERENCES pessoas(id)
);
CREATE INDEX IF NOT EXISTS idx_acessos_data ON acessos_rfid(criado_em);

-- Cada mudança de estado da trava
CREATE TABLE IF NOT EXISTS eventos_porta(
    id              TEXT PRIMARY KEY,
    dispositivo_id  TEXT,
    estado          TEXT NOT NULL,          -- travada | destravada | aberta | fechada
    uid             TEXT,
    pessoa_id       TEXT,
    origem          TEXT,
    offline         INTEGER DEFAULT 0,
    criado_em       TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_porta_data ON eventos_porta(criado_em);

-- ════════════ DADOS INICIAIS ════════════

INSERT OR IGNORE INTO admins(id,nome,email,senha_hash,nivel,ativo,criado_em) VALUES(
    '00000000-0000-0000-0000-000000000001','Admin LuizFabiano','admin@luizfabiano.com',
    'pPswKrd1NOxYsmpyRqQpfELRGlpKx8QZXRqYGXfs7V3jHqkKckQhILe04urp9612',   -- admin123456
    2,1,datetime('now','localtime'));

INSERT OR IGNORE INTO configuracoes(chave,valor,descricao,atualizado_em) VALUES
    ('alarme_sensibilidade',     'alta',                       'Sensibilidade do alarme',                datetime('now','localtime')),
    ('tempo_emprestimo_horas',   '4',                          'Horas padrao emprestimo',                datetime('now','localtime')),
    ('telegram_ativo',           '0',                          'Notificacoes Telegram',                  datetime('now','localtime')),
    ('facial_threshold',         '0.55',                       'Limiar reconhecimento facial',           datetime('now','localtime')),
    ('nome_lab',                 'Laboratorio de Informatica', 'Nome do laboratorio',                    datetime('now','localtime')),
    ('permitir_autoatendimento', '1',                          'Retirada autonoma via QR',               datetime('now','localtime')),
    ('rfid_niveis_autorizados',  'professor,tecnico,admin',    'Niveis que destravam a trava pelo cracha (separados por virgula)', datetime('now','localtime'));
