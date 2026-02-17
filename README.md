# Sistema de Medición de Ciclos - ESP32 WROVER Kit

Proyecto adaptado de ESP32-S3 para compatibilidad con ESP32 clásico (WROVER Kit).

## 📋 Cambios respecto a ESP32-S3

| Aspecto | ESP32-S3 | ESP32 WROVER |
|---------|----------|--------------|
| GPIO Sensor | GPIO10 | **GPIO33** |
| Canal ADC | ADC_CHANNEL_9 | **ADC_CHANNEL_5** |
| Dual-Core | ✅ | ✅ |

## 🔧 Requisitos

- ESP-IDF v5.x instalado
- ESP32 WROVER Kit
- Sensor conectado a **GPIO33**

## 🚀 Compilación y Flasheo

```powershell
# 1. Configurar entorno
. C:\Users\Admin\esp\v5.5.1\esp-idf\export.ps1

# 2. Establecer target (solo primera vez)
idf.py set-target esp32

# 3. Compilar
idf.py build

# 4. Flashear (reemplaza COM3 con tu puerto)
idf.py -p COM3 flash

# 5. Monitorear
idf.py -p COM3 monitor
```

## ⚙️ Configuración

Edita `main/main.c` para cambiar:

```c
#define WIFI_SSID "HIMEX05"
#define WIFI_PASSWORD ""
#define API_KEY "tu_api_key"
#define FIREBASE_PROJECT_ID "tu_proyecto"
```

## 🔌 Conexión del Sensor

```
Sensor → GPIO33 (ESP32 WROVER)
        ↓
    ADC1_CHANNEL_5
        ↓
    Lectura 0-4095
        ↓
    Conversión a voltaje (0-5V)
```

## 📊 Arquitectura Dual-Core

- **Core 0**: Tarea de medición (prioridad 10 - tiempo crítico)
- **Core 1**: Tarea de upload (prioridad 5) + Monitoreo (prioridad 3)

## 📝 Logs Esperados

```
╔═══════════════════════════════════════════════════════╗
║  MEDICIÓN DE CICLOS - ESP32 WROVER KIT (Dual-Core)   ║
╚═══════════════════════════════════════════════════════╝

⚙️ Sistema optimizado para ESP32 WROVER Kit
   Sensor conectado a GPIO33 (ADC1_CH5)
✅ ADC configurado en GPIO33 (ESP32 WROVER)
✅ WiFi conectado - IP: 192.168.1.100
✅ Tiempo sincronizado vía NTP
🔧 Arquitectura dual-core iniciada
```
