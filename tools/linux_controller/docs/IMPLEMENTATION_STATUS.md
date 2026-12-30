> **DOCUMENTACIÓN HISTÓRICA 1.1.0**
>
> Este documento conserva la información del controlador original.
> Sus resultados no certifican la adaptación Waveshare UART.
> Consulta el [estado actual](WAVESHARE_UART.md).

# Mac3 Linux Controller 1.1.0

**APTO PARA USO ORDINARIO — BASELINE 1.1.0 CONSOLIDADO.**

El usuario confirmó LF.2–LF.5 en Cinnamon X11 y LF.6.1–LF.6.2 sobre
Waveshare, incluida la entrada española desde el teclado virtual. El
[registro por fase](HARDWARE_VALIDATION.md) identifica la procedencia.
En LF.7 Codex ejecutó las 113 pruebas del wheel instalado con Xvfb y
verificó que sus 25 módulos coinciden byte a byte con la entrega validada.
La revisión de cierre solo modifica documentación y distribución.

| Área | Estado | Evidencia |
|---|---|---|
| UI-001 | IMPLEMENTED · TESTED | Prioridad ACM1, lista vacía, selección manual y refresco bloqueado |
| UI-002 | IMPLEMENTED · TESTED | ES/US, ISO 0A y liberaciones compartidas |
| UI-003 | IMPLEMENTED · TESTED | Tres categorías semánticas estables |
| UI-004 | IMPLEMENTED · TESTED | Dos paletas y cambio con sesión y captura activas |
| UI-005 | IMPLEMENTED · TESTED | Detector, errores, timeout y cancelación |
| UI-006 | IMPLEMENTED · TESTED | Pie visible y apertura del enlace interceptada en prueba |
| UI-007 | IMPLEMENTED · TESTED | Panel Tk, interacción y pérdida de foco simulada |
| UI-008 | IMPLEMENTED · TESTED | Preferencias temporales, corrupción y escritura atómica |

**Límites de 1.1.0.** Texto US conserva el mapa US y el máximo de 125
bytes codificados. Sin ACK individual, el estado remoto puede quedar
indeterminado. Faltan pruebas físicas de desconexión inesperada, corte
de captura, resincronización y saturación extrema. P continúa deshabilitado
y sin validar. No se realizó auditoría independiente ni ejecución con
Python 3.11 real. No se declara aptitud para producción.

## Antecedentes de 1.0.0 consolidado en V6

Veredicto histórico de 1.0.0 en la configuración probada. Se mantiene la
versión 1.0.0. El archivo SHA256SUMS identifica la revisión distribuida.
El alcance no incluye certificación de producción.

- IMPLEMENTED · Aplicación, demo, perfil Mac3 y transportes. MLC-001 corregido
  con negociación explícita de XI 2.2, mínimo del backend del MousePad.
- TESTED · 73 pruebas automatizadas correctas. El usuario confirmó la demo,
  Cinnamon X11 y V5.1–V5.10 sobre Waveshare, incluida la corrección MLC-001.
- BLOCKED · La única prueba omitida en V6 requiere un display Tk accesible.
- PARTIAL · Python 3.14.10 probado. Falta ejecutar Python 3.11 real. No se
  realizó la auditoría independiente de Carbon.
- HARDWARE_VALIDATION_REQUIRED · Desconexión física inesperada, interrupción
  física de una captura, resincronización tras fallos, saturación extrema y P.
  El posicionamiento absoluto sigue deshabilitado.

## Revisión interna de seguridad y ciclo de vida

**Defectos demostrados.** El wheel anterior contenía la consulta XI 2.0.
Se conserva íntegramente el pointer.py validado por el usuario y se incorpora
a ambas distribuciones. Además, el worker podía finalizar entre el sondeo de
resultados y la comprobación de cierre. Una prueba reprodujo la destrucción
anticipada de la ventana. El nuevo orden permite procesar la advertencia
final antes de cerrar. Solo se modificó el orden de consulta en la vista.

**Inspección estática y cobertura automatizada.** Un worker por generación
posee el transporte. La FIFO acepta 16 solicitudes ordinarias y reserva 128
posiciones para liberaciones. La reserva no adelanta operaciones. La admisión
rechaza sesiones antiguas y registra saturación. Los alias de modificadores
comparten leases y solo el último propietario libera. Se descartan las
liberaciones de pulsaciones invalidadas antes de transmitir. Un fallo de
escritura conserva el recuento conocido y termina la sesión sin reintento.

La captura ocupa al mismo worker hasta validar la imagen o fallar. Cancelar
la vista mantiene la exclusividad. El timeout deja ERROR. La reconexión
simulada descarta restos y tickets antiguos. En el puerto físico, observar
silencio no prueba que el parser remoto esté sincronizado. Tras un corte
hay que verificar localmente el estado antes de abrir otra sesión. El cierre
tiene un plazo de emergencia y no garantiza que todas las liberaciones
lleguen al invitado. La ausencia de ACK impide confirmar el estado remoto.

**Garantías pendientes.** La validación de 125 bytes por orden T no acredita
espacio libre en la cola de 1024 caracteres del firmware. Envíos consecutivos
pueden perder texto. Esperar a que termine el invitado. No se añadió control
de flujo ni reintento. Los resultados ordinarios no demuestran tolerancia
a los fallos físicos enumerados arriba.

En el baseline se conserva la negociación XI 2.2 de MLC-001. El usuario
identifica también MLC-002 como validado. La documentación V6 recibida
describe la carrera de cierre sin un identificador explícito. Se mantuvieron
su corrección y su prueba test_close_processes_last_release_warning.
