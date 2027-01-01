# VCT Amplificador

Sube el volumen de todo Windows (juegos, videos, música) hasta el 1000 %, donde 100 % es el volumen normal. Un solo `.exe`, sin drivers ni instalación.

**[Descargar la última versión](https://github.com/CrissyjuanxD/Vctamplificador/releases/latest)** · Windows 10 (2004 o posterior) y Windows 11, 64 bits.

## Uso

- Mueve el control, o usa `−` / `+`, la rueda del ratón o las flechas.
- Al cerrar la ventana la app sigue en segundo plano, junto al reloj.
- Para quitarla del todo: clic derecho en su icono y **Salir**. Los volúmenes vuelven a como estaban.
- En ese menú también están **Iniciar con Windows** y **Proteger parlantes**, que quita los graves muy profundos.

## Cómo funciona

Baja casi a cero el volumen de cada programa, captura ese audio, lo amplifica con un limitador para que no sature y lo reproduce en el dispositivo predeterminado. En 100 % no interviene.

Por eso, mientras amplifica, los programas aparecen casi en cero en el mezclador de volumen. Es normal.

## Límites

- Añade un pequeño retraso al sonido.
- No amplifica programas que usan el audio en modo exclusivo.
- Todo el sonido sale por el dispositivo predeterminado.
- Si un programa se cierra mientras se amplifica, Windows puede recordar su volumen bajo. Se corrige al abrirlo con VCT Amplificador en marcha, o a mano en el mezclador de volumen.
- Los niveles altos comprimen el sonido y exigen más a los parlantes. Con audífonos, sube poco a poco.

## Compilar

```
cmake -S . -B build -A x64
cmake --build build --config Release
```
