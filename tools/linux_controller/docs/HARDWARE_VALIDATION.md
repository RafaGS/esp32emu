> **DOCUMENTACIÓN HISTÓRICA 1.1.0**
>
> Este documento conserva la información del controlador original.
> Sus resultados no certifican la adaptación Waveshare UART.
> Consulta el [estado actual](WAVESHARE_UART.md).

# Validación ordinaria de Mac3 Linux Controller

## 1.1.0 · Resultados confirmados por el usuario en LF.7

El usuario confirmó como superadas las seis comprobaciones siguientes.
Codex registró los resultados y no realizó las pruebas físicas.

| Fase | Comprobación | Resultado |
|---|---|---|
| LF.2 | Apariencia y ergonomía en Cinnamon X11 | Superada |
| LF.3 | Claro, Oscuro y Sistema, incluidos cambios del tema del escritorio | Superada |
| LF.4 | ES/US, liberación de modificadores y persistencia | Superada |
| LF.5 | Pie by minibots, enlace y redimensionamiento | Superada |
| LF.6.1 | Conexión serie y regresión funcional sobre Waveshare real | Superada |
| LF.6.2 | Ñ, Ç, acentos, diéresis, signos de apertura, símbolos ISO y flechas | Superada |

La versión del recurso de teclado del Macintosh no está documentada. El
resultado se limita a la configuración probada. Texto US conserva el mapa
US del firmware y el límite de 125 bytes codificados. LF.6.2 corresponde
al teclado virtual. No se validó texto Unicode por el comando T.

## 1.0.0 · Histórico V5

El usuario confirmó la demo y la interacción en Cinnamon X11, además de
las diez fases siguientes en Waveshare. No se repitieron físicamente en V6.

| Fase | Comprobación | Resultado |
|---|---|---|
| V5.1 | Conexión serie | Superada |
| V5.2 | Captura real y PNG | Superada |
| V5.3 | Movimiento relativo | Superada tras corregir MLC-001 |
| V5.4 | Clic, doble clic y arrastre | Superada |
| V5.5 | Teclado y texto | Superada |
| V5.6 | Modificadores, combinaciones y Caps Lock | Superada |
| V5.7 | Ctrl+Shift+S desde el MousePad | Superada |
| V5.8 | Liberación al perder foco | Superada |
| V5.9 | Desconexión y reconexión normales | Superada |
| V5.10 | Cierre y estabilidad | Superada |

**MLC-001 corregido y validado físicamente.** Funcionaban los clics pero
faltaba movimiento al negociar XI 2.0. En la prueba aislada con XI 2.2 el
usuario registró 1036 RawMotion, 10 ButtonPress y 10 ButtonRelease, con
deltas correctos. XI 2.2 es el mínimo del backend actual.

Quedan fuera de estos resultados la desconexión física inesperada, el corte
físico del volcado, la resincronización tras fallo, la saturación extrema y P.

## Procedimiento para repetir las comprobaciones

Realizar con el responsable del equipo presente. Registrar versión de aplicación,
firmware ya instalado, puerto, hora, estado del invitado y resultado de cada paso.
No arrancar otro monitor serie en paralelo. No usar herramientas de programación,
reinicio, cambios de líneas de control ni acciones sobre el C6.

1. **Sin placa.** En Cinnamon X11 ejecutar las pruebas y la demo del README.
   Exigir que la prueba Tk pase. Verificar el patrón, zoom, redimensionamiento,
   guardado PNG y conservación de la imagen al cancelar. Tomar el pad, mover
   más de un ancho de pantalla, comprobar inmovilidad local, soltar con Esc,
   volver a tomarlo y cambiar de ventana. Verificar que se devuelve el puntero.
   Probar el atajo dentro, fuera y sin foco. Si falla Esc, el foco, el grab
   o la GUI, detenerse antes de conectar hardware.
2. **Preparación.** Usar una sesión desechable del Mac sin datos pendientes.
   Asegurar acceso local alternativo para revisar entradas retenidas. Identificar
   físicamente el conector de consola del P4 y contrastar el puerto en Linux.
   Excluir el C6 y dispositivos ajenos. Si hay dudas, detenerse. Confirmar que
   se acepta el riesgo de reset al abrir y cerrar, en particular con el bridge.
3. **Solo conexión.** Seleccionar el puerto expresamente. Verificar la política
   de puerto de PROTOCOL_MAC3. Conectar una vez. Esperar CONNECTED y
   UNCONFIRMED y observar la pantalla local. Ante arranque inesperado, ERROR,
   inestabilidad o cambios de dispositivo, detener la prueba sin reconectar.
4. **Lectura.** Con Mac iniciado y sin entradas mantenidas solicitar s desde
   Capturar. Comparar contenido, colores y proporción con el invitado. Guardar
   PNG y abrirlo aparte. Exigir AVAILABLE y ausencia de errores. Si hay timeout
   o volcado dañado, esperar el cierre y diagnosticar el flujo antes de continuar.
5. **Teclado.** En un documento temporal probar A, Return, Shift+A, ambos
   Shift compartidos, Caps en ambos estados, flechas y Command+A. Comprobar
   en pantalla que no quedan modificadores activos después de liberar y cambiar
   de foco. Probar texto corto con mayúsculas, tab y salto. Esperar el final.
6. **Ratón.** Probar pasos pequeños en ambos ejes, clic y arrastre sobre un
   área inocua. Comprobar Esc, pérdida de foco y recuperación local. No usar P.
7. **Exclusividad.** Repetir captura desde el pad, después mantener el botón
   sobre una zona vacía, capturar y soltar durante la recepción. Verificar en
   el registro que la liberación sale después del volcado y comprobarla en el
   invitado. Repetir con cancelación de vista. Si hay incertidumbre, suspender
   las pruebas y revisar el estado remoto localmente. No repetir órdenes a ciegas.
8. **Salida.** Desconectar primero en reposo. Solo si todo fue correcto repetir
   con Shift mantenido y verificar liberación localmente. Comprobar que el
   puerto queda libre y que no hubo arranque inesperado. Conservar registro
   y resultados sin datos personales. Reservar fallos inducidos al simulador.

## Procedimiento para repetir la validación de 1.1.0

1. Sin hardware, iniciar --demo en Cinnamon X11. Comparar ES y US con las
   imágenes de docs/images. Probar ambos temas, Sistema y el cambio externo
   de apariencia habitual. Confirmar que no se pierde el puntero ni cambia
   el estado de Shift, y que los píxeles de la captura se conservan.
2. Cambiar distribución con los dos Shift activos. Verificar una sola
   liberación compartida. Durante la captura, comprobar que el cambio de
   distribución se rechaza y el cambio de tema sigue disponible.
3. Redimensionar, comprobar pie, enlace y preferencias tras reiniciar.
   Comprobar la selección de puerto al refrescar, sin conexión automática.
4. Solo bajo supervisión, identificar la consola del P4 y seguir el
   procedimiento anterior. En el Macintosh seleccionar español ISO. Probar
   Ñ, Ç, º, <, >, ¿, ¡, acento y diéresis. Registrar modelo y recurso del
   invitado si hay diferencias. Con mapa US verificar el campo Texto US.
5. Repetir V5.1–V5.10 y comprobar MLC-001 y el cierre con entradas mantenidas.
   Detenerse ante cualquier estado remoto incierto. La validación de 1.0.0
   no sustituye la de 1.1.0.
