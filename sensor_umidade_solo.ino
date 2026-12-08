/*
  ESP32 - Umidade do solo com FreeRTOS
  ------------------------------------------------------------

  Tarefas (cada uma com seu próprio ciclo):
    - tarefaSensor      : lê o sensor (média de amostras) e distribui o valor
    - tarefaBomba       : aplica a histerese (30% / 33%) e aciona o LED da bomba
    - tarefaComunicacao : única dona do Wi-Fi/MQTT; publica no Adafruit IO

  Fluxo de dados:
    tarefaSensor --(filaBomba)--> tarefaBomba
    tarefaSensor --(filaMqtt)---> tarefaComunicacao --> Adafruit IO
*/

#include <WiFi.h>
#include <PubSubClient.h>

// ======================= WI-FI =======================
const char* WIFI_SSID     = "wifi";
const char* WIFI_PASSWORD = "senha-wifi";

// ======================= ADAFRUIT IO (MQTT) =======================
const char* AIO_SERVER   = "io.adafruit.com";
const int   AIO_PORT     = 1883;
const char* AIO_USERNAME = "username";
const char* AIO_KEY      = "secret";
const char* AIO_FEED_KEY = "umidade-solo";   // chave do feed criado no Adafruit IO

char topicoUmidade[128];

// ======================= SENSOR, LED E LIMIARES =======================
const int PINO_SENSOR = 34;      // ADC1 (não conflita com o Wi-Fi)
const int VALOR_SECO  = 2900;    // Calibre ao ar livre / solo seco
const int VALOR_UMIDO = 1100;    // Calibre na água / solo úmido
const int AMOSTRAS    = 10;      // média de leituras para estabilizar o ADC

const int   PINO_LED_BOMBA       = 25;
const float LIMIAR_LIGAR_BOMBA   = 30.0;   // liga se umidade < 30%
const float LIMIAR_DESLIGAR      = 33.0;   // desliga ao atingir >= 33% (evita oscilar em 30%)

// ======================= TEMPORIZAÇÃO =======================
const unsigned long PERIODO_LEITURA      = 2000;    // leitura do sensor / decisão da bomba
const unsigned long INTERVALO_PUBLICACAO = 10000;   // envio ao Adafruit IO
const unsigned long INTERVALO_WIFI       = 5000;
const unsigned long INTERVALO_MQTT       = 5000;

// ======================= VARIÁVEIS TEMPORÁRIAS =======================
volatile float umidadeAtual = NAN;
volatile bool  bombaLigada  = false;

// ======================= FILAS =======================
struct Mensagem {
  const char* topico;
  char payload[16];
};

QueueHandle_t filaMqtt;    // sensor -> comunicação
QueueHandle_t filaBomba;   // sensor -> bomba (guarda sempre só a leitura mais recente)

WiFiClient   espClient;
PubSubClient mqttClient(espClient);

// ======================= LEITURA DO SENSOR =======================
float lerUmidadePercentual() {
  long soma = 0;
  for (int i = 0; i < AMOSTRAS; i++) {
    soma += analogRead(PINO_SENSOR);
    vTaskDelay(pdMS_TO_TICKS(5));   // cede a CPU entre amostras
  }
  float leitura = (float)soma / AMOSTRAS;

  float percentual = (VALOR_SECO - leitura) * 100.0f / (float)(VALOR_SECO - VALOR_UMIDO);
  if (percentual < 0.0f)   percentual = 0.0f;
  if (percentual > 100.0f) percentual = 100.0f;
  return percentual;
}

// ======================= TAREFA: SENSOR =======================
void tarefaSensor(void* pv) {
  TickType_t ultimo = xTaskGetTickCount();
  unsigned long tUltimoEnvio = 0;
  bool primeiroEnvio = true;

  for (;;) {
    float u = lerUmidadePercentual();
    umidadeAtual = u;

    // Entrega a leitura à tarefa da bomba (sobrescreve se ainda não foi consumida)
    xQueueOverwrite(filaBomba, &u);

    // Publica no Adafruit IO no intervalo definido
    unsigned long agora = millis();
    if (primeiroEnvio || agora - tUltimoEnvio >= INTERVALO_PUBLICACAO) {
      primeiroEnvio = false;
      tUltimoEnvio = agora;

      Mensagem m;
      m.topico = topicoUmidade;
      dtostrf(u, 1, 1, m.payload);
      xQueueSend(filaMqtt, &m, 0);   // sem espera: se a fila estiver cheia, descarta
    }

    vTaskDelayUntil(&ultimo, pdMS_TO_TICKS(PERIODO_LEITURA));
  }
}

// ======================= TAREFA: BOMBA (decisão + LED) =======================
void tarefaBomba(void* pv) {
  float umidade;
  bool ligada = false;

  for (;;) {
    // Dorme até o sensor entregar uma nova leitura
    if (xQueueReceive(filaBomba, &umidade, portMAX_DELAY) == pdTRUE) {

      if (!ligada && umidade < LIMIAR_LIGAR_BOMBA) {
        ligada = true;
      } else if (ligada && umidade >= LIMIAR_DESLIGAR) {
        ligada = false;
      }

      bombaLigada = ligada;
      digitalWrite(PINO_LED_BOMBA, ligada ? HIGH : LOW);

      Serial.printf("Umidade: %.1f%% | Bomba (LED): %s\n", umidade, ligada ? "LIGADA" : "DESLIGADA");
    }
  }
}

// ======================= TAREFA: COMUNICAÇÃO (Wi-Fi + MQTT) =======================
void tarefaComunicacao(void* pv) {
  unsigned long tWifi = 0;
  unsigned long tMqtt = 0;
  Mensagem m;

  char clientId[32];
  snprintf(clientId, sizeof(clientId), "ESP32-Solo-%08X", (uint32_t)ESP.getEfuseMac());

  for (;;) {
    unsigned long agora = millis();

    // --- Wi-Fi ---
    if (WiFi.status() != WL_CONNECTED) {
      if (agora - tWifi >= INTERVALO_WIFI) {
        tWifi = agora;
        Serial.println("Wi-Fi desconectado. Tentando reconectar...");
        WiFi.disconnect();
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
      }
    }
    // --- MQTT ---
    else if (!mqttClient.connected()) {
      if (agora - tMqtt >= INTERVALO_MQTT) {
        tMqtt = agora;
        Serial.print("Conectando ao Adafruit IO...");
        if (mqttClient.connect(clientId, AIO_USERNAME, AIO_KEY)) {
          Serial.println(" conectado!");
        } else {
          Serial.printf(" falhou (rc=%d). Nova tentativa em 5s\n", mqttClient.state());
        }
      }
    }

    // --- Publica o que a tarefa do sensor enfileirou ---
    if (mqttClient.connected()) {
      mqttClient.loop();
      while (xQueueReceive(filaMqtt, &m, 0) == pdTRUE) {
        bool ok = mqttClient.publish(m.topico, m.payload);
        Serial.printf("Publicado em %s -> %s %s\n", m.topico, m.payload, ok ? "[OK]" : "[ERRO]");
      }
    } else {
      // Sem conexão: descarta para não enviar dados velhos depois
      while (xQueueReceive(filaMqtt, &m, 0) == pdTRUE) { }
    }

    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// ======================= SETUP / LOOP =======================
void setup() {
  Serial.begin(115200);
  analogReadResolution(12);

  pinMode(PINO_LED_BOMBA, OUTPUT);
  digitalWrite(PINO_LED_BOMBA, LOW);

  snprintf(topicoUmidade, sizeof(topicoUmidade), "%s/feeds/%s", AIO_USERNAME, AIO_FEED_KEY);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  mqttClient.setServer(AIO_SERVER, AIO_PORT);

  filaMqtt  = xQueueCreate(10, sizeof(Mensagem));
  filaBomba = xQueueCreate(1, sizeof(float));

  if (filaMqtt == NULL || filaBomba == NULL) {
    Serial.println("Falha ao criar as filas. Reinicie o ESP32.");
    while (true) { delay(1000); }
  }

  // Sensor e bomba no núcleo 1; comunicação no núcleo 0 (junto da pilha Wi-Fi)
  xTaskCreatePinnedToCore(tarefaSensor,      "Sensor",      4096, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(tarefaBomba,       "Bomba",       3072, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(tarefaComunicacao, "Comunicacao", 6144, NULL, 3, NULL, 0);
}

void loop() {
  // Todo o trabalho está nas tarefas
  vTaskDelete(NULL);
}
