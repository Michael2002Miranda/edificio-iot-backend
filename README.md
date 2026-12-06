# Edificio Los Álamos · Backend

Base de datos en Supabase y firmware de las dos placas.

## Contenido

```
supabase/schema.sql              tablas, RLS, Realtime y Storage
firmware/edificio_iot/           ESP32 DevKit (lógica local + Supabase)
firmware/edificio_cam/           ESP32-CAM (stream + fotos a Storage)
```

## 1. Base de datos

1. Crea el proyecto en Supabase.
2. SQL Editor -> New query -> pega todo `supabase/schema.sql` -> Run.
3. Authentication -> Providers -> Email: desactiva **Confirm email**.
4. Authentication -> Users: crea
   - `panel@casa.local` (panel web)
   - `dispositivo@casa.local` (las dos placas)
5. Storage: el script crea el bucket público `camara`.

## 2. Firmware

Instala en Arduino IDE: **MFRC522**, **LiquidCrystal I2C**, **ESP32Servo**.

En los dos sketches cambia:

```cpp
const char* WIFI_SSID = "TU_RED";
const char* WIFI_PASS = "TU_CLAVE";
const char* DEVICE_PASS = "TU_CLAVE_DISPOSITIVO";
```

La URL y la clave publicable de Supabase ya están puestas.

- DevKit: placa **ESP32 Dev Module**.
- Cámara: placa **AI Thinker ESP32-CAM**, Huge APP, PSRAM Enabled.
- Para cargar el DevKit, desconecta el sensor del GPIO 15 (o deja la puerta abierta).

## 3. Comandos

La web inserta en `comandos` textos como:

| accion | Efecto |
|---|---|
| `luz\|101\|1` | Enciende 101 |
| `luz\|101\|0` | Apaga 101 |
| `todas\|0` | Apaga todas |
| `cochera\|abrir` | Abre la reja |
| `puerta\|abrir` | Desbloqueo remoto 10 s |
| `alarma\|1` / `alarma\|0` | Arma / desarma |

El ESP32 los consulta cada 3 s y los marca como `ejecutado`.
