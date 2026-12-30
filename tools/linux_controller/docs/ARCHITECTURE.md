> **DOCUMENTACIÓN HISTÓRICA 1.1.0**
>
> Este documento conserva la información del controlador original.
> Sus resultados no certifican la adaptación Waveshare UART.
> Consulta el [estado actual](WAVESHARE_UART.md).

# Arquitectura y garantías

El hilo de Tk es el único escritor de ConnectionManager e InputEngine.
Los widgets llaman a los motores por identificador lógico. MachineProfile
define la interfaz estructural de configuración, distribución, capacidades,
modificadores, codificación y receptor. Mac3Profile implementa esos métodos.
La versión 1.1 corresponde al perfil. No se asigna versión al firmware.
El gestor bloquea la selección hasta que el worker anterior ha cerrado.

Cada conexión crea una generación, un SerialClient de un solo uso y un worker.
Solo ese hilo abre, lee, escribe y cierra Transport. La condición protege cola,
admisión, invalidación y paso a TRANSMITTING. La E/S ocurre fuera del bloqueo.
Un comando iniciado se completa o falla. La cola FIFO admite 16 solicitudes
ordinarias y reserva 128 posiciones adicionales para liberaciones, más que el
total de teclas lógicas y botón. No hay reordenación. La saturación genera
rechazo y evento. Se evita repetir una operación con resultado indeterminado.

Ticket publica instantáneas inmutables de OperationResult. Las rutas válidas
se enumeran en TRANSITIONS. REJECTED indica que no comenzó la escritura.
FAILED informa de intentos, bytes aceptados y momento de transmisión completa,
si lo hubo. El contador es una cota inferior si falla la llamada al driver.
TRANSMITTED termina en UNCONFIRMED para entrada, y en ACKNOWLEDGED solo
para una respuesta de captura completa y válida. EventBus es síncrono.
Sus observadores deben ser breves y no bloqueantes. La GUI usa SimpleQueue
y after cada 20 ms. Los eventos omiten el texto tecleado.

Los propietarios comparten una tecla canónica. El primer lease pulsa y el
último libera. Las liberaciones dependen del ticket de pulsación. Si se
invalida antes de empezar se descartan ambas mitades. Los leases, el conjunto
transmitted y confirmed desconocido son estados distintos. Al perder foco se
revocan leases, se descarta movimiento y se conservan liberaciones necesarias.
La desconexión además bloquea entradas de forma definitiva y drena liberaciones.
Los fallos generan avisos de incertidumbre. No se reenvían al reconectar.

La captura suspende entrada, descarta movimiento pendiente y preserva leases.
Las liberaciones se aceptan durante el volcado y esperan en la FIFO. La
cancelación de vista nunca adelanta una escritura. Un fallo de captura invalida
el flujo completo y cierra en ERROR. No hay resincronización especulativa.
La desconexión ordinaria puede esperar al timeout de 180 s. Al cerrar la ventana
se acorta la espera de recepción a 3 s. Si vence, falla el transporte y se
notifican liberaciones pendientes. A los 15 s hay salida de emergencia del
proceso, con advertencia por stderr si el worker no ha terminado.

En V6 se corrigió una carrera de notificación. La vista consulta el indicador
de cierre antes de procesar los resultados y avisos. Si el worker termina
durante esa consulta, la salida ordinaria espera al siguiente ciclo de Tk.
Se conserva el plazo de emergencia y el orden de las operaciones serie.

Tk proporciona coordenadas de ventana. RelativePointer abre otra conexión X11,
negocia explícitamente XI 2.2 con XIQueryVersion y rechaza respuestas
inferiores antes de crear la ventana. Un fallo cierra la conexión privada.
Esto corrige MLC-001, validado físicamente por el usuario. En python-xlib
0.33 el atajo xinput_query_version() pide XI 2.0. El backend requiere
**XI 2.2 como mínimo** y selecciona XI_RawMotion para dispositivos maestros y confina el puntero con
GrabPointer a una ventana InputOnly de 1 × 1. Lee los segundos valores FP3232
del evento, acumulando fracciones de los ejes 0 y 1. No genera eventos ni
reposiciona el cursor en bucle. La conexión se cierra con Esc, pérdida de foco
o desconexión. MouseEngine agrupa hasta 256 muestras y limita deltas a int16.
Vacía al cambiar de botón. La aceleración propia del Mac puede seguir activa.
El backend se dirige a ratones relativos X11, sin soporte para tabletas o Wayland.

SimulatedTransport proporciona fragmentación, retraso de lectura, fallos y
escrituras cortas. Mac3Simulator reconoce s y acepta una respuesta arbitraria
para inyectar corrupción, logs o truncamiento. No genera ACK de entrada.

## Capa visual 1.1.0

controls.py mantiene los selectores y la transición ES/US. layouts.py
describe posiciones, categorías y leyendas sin duplicar códigos. profile.py
añade la posición ISO al mapa Mac3. La vista conserva los identificadores
US de las posiciones compartidas. KeyboardEngine sigue agrupando los alias
izquierdos y derechos mediante el identificador canónico del mismo código.

El cambio llama a release_all y conserva los tickets hasta que se hayan
transmitido las liberaciones o se haya invalidado la pulsación original.
Tk comprueba su resultado con after. Una transacción, un botón retenido,
un fallo de liberación o un cambio de sesión impiden un cambio inseguro.
UNCONFIRMED solo certifica transmisión. keyboard.py usa un Canvas con
geometría proporcional, sombra, resaltado y desplazamiento vertical de
pulsación. Los eventos de dibujo no llaman a los motores. La pérdida de foco
descarta además los gestos locales para impedir acciones tardías.

styles.py configura clam una sola vez desde la ventana y aplica las paletas.
Las categorías de teclas son fondo/texto #E0E0E0/#111111, #D4A373/#111111
y #6C7A89/#FFFFFF. footer.py usa medidas de la fuente local para compartir
línea base. Nunito Bold tiene prioridad sobre Trebuchet MS, Verdana y DejaVu Sans.

desktop.py realiza consultas gsettings get con timeout de 600 ms por consulta,
en un hilo independiente activo solo en Sistema. Consulta color-scheme en
org.cinnamon.desktop.interface y org.gnome.desktop.interface, primero el
escritorio activo. Se admiten valores explícitos prefer-dark y prefer-light.
Si faltan se consulta gtk-theme. Dark y Black indican oscuro, Light y los
nombres base Adwaita, Mint-Y, Mint-X y Materia indican claro. Otros nombres
usan oscuro. En el host se encontró gtk-theme Materia-dark-compact, sin
color-scheme en Cinnamon y con default en GNOME. gtk-color-scheme es una
paleta y org.cinnamon.theme name corresponde al tema del shell.

Cada ciclo espera cuatro segundos. El hilo solo publica cadenas en una cola.
Tk la lee cada 200 ms. Al cerrar o pasar a un modo fijo se cancela after,
se señala la parada y se descarta la cola. Una consulta en curso puede
terminar dentro de su timeout. No se modifica la conexión XInput2 ni la serie.

preferences.py persiste únicamente version 1, layout ES/US y mode
system/light/dark. Valida tipos y valores, usa valores iniciales ante
ausencia o corrupción y escribe en un temporal del mismo directorio con
flush, fsync y os.replace. No interviene el worker serie.
