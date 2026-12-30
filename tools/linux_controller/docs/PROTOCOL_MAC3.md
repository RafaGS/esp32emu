> **DOCUMENTACIÓN HISTÓRICA 1.1.0**
>
> Este documento conserva la información del controlador original.
> Sus resultados no certifican la adaptación Waveshare UART.
> Consulta el [estado actual](WAVESHARE_UART.md).

# Evidencias del protocolo Mac3

Rutas relativas a linux_controller. Se localizaron ambos árboles en
`../../referencia/esp32emu` y `../../referencia/esp32mac3`.
Se usa el runtime de `../esp32emu` (E) y la máquina de
`../../referencia/esp32mac3` (M). E/tools/mac3_waveshare_consumer/main/CMakeLists.txt
líneas 1–12 incorpora main.c de MAC3_ROOT. El CMakeCache.txt existente en
build del mismo consumidor, línea 421, apunta a M. Ninguna compilación nueva.

## Transporte y líneas

- E/tools/emu_console.py 33–66 y 230–240. usbmodem en el nombre o ttyACM
  en el basename resuelto usa 115200, DTR alto y RTS bajo. El resto usa
  921600, ambos bajos. Timeout de lectura 0,2 s y pausa ordinaria de 0,1 s.
  PySerial configura antes de abrir, con exclusión POSIX y escritura de 2 s.
  Un bridge o el sistema operativo pueden pulsar las líneas al abrir.
- La herramienta emite LF al abrir por posibles restos de eco de arranque y
  vacía la recepción antes de s. El controlador evita escrituras de apertura
  que pudieran completar una orden residual. Requiere un intervalo de lectura
  vacío en hasta diez lecturas al abrir y drena en reposo. No llama a
  reset_input_buffer. PySerial POSIX 3.5 limpia internamente al abrir.
  El silencio en RX no garantiza que el parser remoto esté vacío. Tras un
  fallo parcial no se debe reconectar sin comprobar el estado de consola.
- E/components/emu/console.c 45–60, 120–139 y 421–451. Buffer de 128,
  termina en LF, omite CR y corta con 127 bytes acumulados. Se envía un LF
  por comando. El log de consola no demuestra ejecución ni identifica un ACK.

## Teclado, texto y puntero

M/main/main.c 199–259 define usage_to_mac. La tabla del perfil se extrajo
de esos usos US. A es 00, Caps 39. Las líneas 261–287 comparten Control 3B,
Shift 38, Option 3A y Command 37 entre lados. El parser 628–685 recibe
códigos **virtuales Mac** hexadecimales. k pulsa durante 80 ms, K usa 1/0.
M/components/mac3/adb.c 33–64 traduce Control y flechas. 3C y 3D en ADB
corresponden aquí a derecha y abajo. Por eso las teclas derechas siguen
los alias HID. Caps transmite cambios de estado 39, sin evidencia de LED
ni de alternancia automática en el parser. El panel mantiene su bloqueo
local hasta otro clic o revocación. El usuario confirmó Caps Lock en V5.6.

M/main/main.c 641–659 omite espacios iniciales y solo reconoce barra inversa
seguida de n. Aunque el buffer local es de 256, T y espacio consumen dos de
los 127 bytes disponibles. Se rechazan espacios iniciales, la secuencia
literal ambigua, CR, texto vacío, no ASCII y exceso de 125 bytes escapados.
LF real se codifica como dos bytes. Tab y retroceso son bytes 09 y 08.
Otras barras son literales. No hay escapes especiales de tab ni retroceso.
M/components/mac3/input.c 41–46 y 169–249 contiene tablas US de imprimibles,
retorno, tab y retroceso. La cola de 1024 caracteres deja de aceptar al
llenarse. El core genera Shift y eventos por fotogramas. No hay garantía
de espacio libre entre envíos. No se divide el texto ni se admite con
teclas mantenidas. Se requiere esperar a que el invitado termine.

M/main/main.c 674–685 y M/components/mac3/input.c 24–27, 48–73 y 123–151.
m lleva dx dy y botón decimal. Cola de 64 eventos, 32 teclas y separación
de tres frames entre cambios de botón. mac_internal.h 314 almacena deltas
int16. adb.c 67–79 limita a ±63 por consulta y descuenta lo entregado.
P existe y queda fuera de la UI. Sigue sin validación física.

MLC-001 afectaba al origen de los deltas en Linux. El backend actual exige
XInput 2.2 como mínimo. La corrección, validada físicamente por el usuario
en V5.3, conserva intactos el comando m y el formato de los botones.

## Imagen

E/components/emu/console.c 185–208, 220–270 y 446–454. s llama al volcado
de máquina si está iniciada. L es el panel y no se usa. M/main/main.c 191–195
y M/components/mac3/mac.c 287–300 delegan el tamaño y render al modelo.
Se utiliza la cabecera recibida, independientemente de los 1280 × 800 del panel.

El emisor escribe LF, EMUSCREEN ancho alto repeat y LF. Calcula repeat según
proporción de píxel con mínimo 1. Recorre filas de arriba abajo en grupos de
12, píxeles de izquierda a derecha, intercambia bytes a RGB565 big-endian
y emite bloques independientes de 96 bytes (128 caracteres), con padding
estándar en el último y LF por línea. Doce filas completas ocupan un múltiplo
de 96 para cualquier ancho entero. Termina con EMUSCREEN END y LF. Un error
de memoria puede emitir EMUSCREEN ERROR sin terminador.

E/tools/emu_console.py 33 y 89–144 recibe primero bloques de 65536 hasta
180 s, ignora líneas ajenas a Base64, tolera repeat ausente y usa repetición
vertical tras expandir R5 G6 B5 replicando los bits altos. La implementación
local exige los tres números del emisor, LF o CRLF completo, Base64 canónico,
longitudes exactas y terminador. Acepta preámbulo y logs ESP reconocibles
I/W/E/D/V con timestamp, también con color ANSI inicial. Rechaza ruido
ambiguo entre bloques. Límite local configurable de 32 MiB de flujo y
1280 × 1280 tras repetir filas, con línea máxima de 4096 bytes al decodificar.
No existe checksum de extremo a extremo. Una corrupción que mantenga longitud
y Base64 válido podría pasar inadvertida.

## Posiciones españolas ISO incorporadas en 1.1.0

E/components/emu/emu.c 1095–1098 y 1118–1137 canaliza usos de teclado.
M/main/main.c 203–259 contiene su correspondencia con los códigos virtuales
Mac. Se contrastaron las leyendas con XKB local en /usr/share/X11/xkb/symbols/es
5–25, latin 120–135 y pc 14. Esas tablas documentan la posición española
física y los símbolos Shift. No identifican el recurso de teclado activo
en el Macintosh.

| Leyenda ES y Shift | Identificador | HID hex | Mac hex | Línea de M/main/main.c |
|---|---|---|---|---|
| º ª | acento grave US | 35 | 32 | 227 |
| ' ? | menos US | 2D | 1B | 219 |
| ¡ ¿ | igual US | 2E | 18 | 220 |
| grave y circunflejo | corchete izquierdo | 2F | 21 | 221 |
| + * | corchete derecho | 30 | 1E | 222 |
| Ñ | punto y coma US | 33 | 29 | 225 |
| agudo y diéresis | apóstrofo US | 34 | 27 | 226 |
| Ç | barra inversa US | 31 o 32 | 2A | 223–224 |
| < > | ISO, izquierda de Z | 64 | 0A | 257 |
| coma y punto y coma | coma US | 36 | 2B | 228 |
| punto y dos puntos | punto US | 37 | 2F | 229 |
| - _ | barra US | 38 | 2C | 230 |

Todas las posiciones expuestas tienen código demostrado. No se crean
códigos para caracteres Unicode ni para combinaciones sin verificar.
M/components/mac3/adb.c 33–43 deja pasar estas posiciones y traduce las
excepciones de Control y flechas. M/main/main.c 261–287 conserva la semántica
compartida de modificadores. Las rutinas k/K en 660–672 llaman a mac_key
en M/components/mac3/input.c 48–61. El resultado depende del mapa seleccionado
dentro del Macintosh y de su tratamiento de teclas muertas y del teclado ISO.

Para usar ES, seleccionar el recurso español ISO en el invitado y comprobar
primero las posiciones con su visor de teclado o un documento temporal.
Para T con resultado US predecible, volver al recurso US del invitado.
Una traducción automática fiable requeriría identificar la versión del
recurso, demostrar secuencias de composición y verificar el flujo de entrada.
1.1.0 no implementa dicha traducción ni envía UTF-8.

### Resultado LF.6.2 registrado en LF.7

El usuario confirmó en el Macintosh probado la entrada desde el teclado
virtual ES de Ñ, Ç, acentos, diéresis, signos de apertura, símbolos ISO y
flechas. Codex no ejecutó la prueba física. No consta una versión concreta
del recurso de teclado del invitado. La distribución activa del Macintosh
sigue determinando el carácter producido por cada posición.

**Texto US** permanece independiente del selector ES/US. El comando T usa
el mapa US del firmware, con hasta 125 bytes tras codificar escapes. No
acepta Ñ, Ç ni vocales acentuadas como texto UTF-8. Para esos caracteres
se utiliza el teclado virtual ES con un mapa compatible en el invitado.
