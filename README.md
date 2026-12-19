# Perfect Pop

## Motivation 

Have you ever burnt popcorn? Or stopped the microwave too early and had a bunch of unpopped kernels?

Well, I have. 

One evening, while preparing popcorn for a movie night with my wife, I started counting the pops and noticed how the popping rate changed over time.

This gives us a histogram of the pops over time. 

// plot of a Bell curve 

Suddenly an idea came to mind: 
What if this characteristic is always the same?

You can change the microwave, the power, the brand of the popcorn, but the shape of this curve remains. 

// plot of the effect of different microwave power setting, and number of kernels in the bag

The higher the microwave power, the faster the kernels will pop. But if you leave everything else unchanged, the curve gets squeezed, but the shape remains the same. Also the area under the curve (i.e. the total number of kernels in the bag) will be the same. 

If this is true (to be proven...), and we count the pops during the making of the popcorn, then we can plot the histogram and fit a curve to the observed popping rate, and predict how many more kernels might pop. 

// plot of the Bell curve fit

With this the optimal heating time can be calculated without knowing the number of kernels, or even the power of the microwave. 

Could the changing popping rate help predict when to stop heating? My hypothesis is that different batches follow a sufficiently similar pattern to make this possible. The plan is to detect individual pops, estimate their rate over time, and test whether fitting a model can predict the remaining popping activity without knowing the batch size or microwave power in advance.

## Architecture 

I found an STM32 F769 Discovery board in my drawer. It seemed suitable, as it has microphones to capture the pops, and a screen to display the statistics, or maybe plot the histogram. Also in the last few months I only worked on POSIX systems (mainly QNX, embedded linux), so I kind of felt glad to drop back to bare metal. 

### HW 

STM32 F769 Disco board ... todo ... 

### System architecture 

// todo ... 


## Why this project?  

Is this complete over-engineering? 
Yes. 
Is this more engineering than movie night strictly requires? 
Yes. 
Am I learning something with this project? 
Yes. 
Am I having fun? 
Absolutely.

## LVGL setup in STM32CubeIDE

`Middlewares/lv_conf.h` is the project's LVGL configuration. It is copied from
`Middlewares/lvgl/lv_conf_template.h`, with the first `#if 0` changed to `#if 1`.
Keep it next to the `lvgl` directory: LVGL's default relative include resolves
to this location. Do not edit the generated `lv_conf_internal.h`.

The display uses `LV_COLOR_FORMAT_ARGB8888` to match LTDC's input format.
Examples and demos are disabled. The display task initializes LVGL, registers
`HAL_GetTick`, and calls `lv_timer_handler()` periodically.

LVGL renders directly into one 800 x 480 x 4-byte framebuffer shared with LTDC
at `0xC0000000` in external SDRAM (1,536,000 bytes / 1,500 KiB). The flash
linker script reserves `.sdram_framebuffer` as a 32-byte-aligned `NOLOAD`
section; `display_init()` clears it after `MX_FMC_Init()` has initialized SDRAM.
The non-cacheable MPU region covers all 16 MiB of SDRAM as Normal memory.
The first 2 MiB are reserved for the display; linker assertions check the
framebuffer base address and prevent overlap with the audio recording buffer.

The path is LVGL -> SDRAM framebuffer -> LTDC -> DSI -> panel, using
`LV_DISPLAY_RENDER_MODE_DIRECT` without a pixel copy in the flush callback.
Automatic DSI refresh is disabled by the display driver. Once the last dirty
area has been drawn, the flush callback starts a manual full-panel transfer
and polls end-of-refresh, yielding the display task between checks. It calls
`lv_display_flush_ready()` only after that transfer completes, so LVGL cannot
modify the single buffer while LTDC/DSI reads it. No DSI IRQ handler is needed.
This is a single-buffer implementation; panel TE synchronization and parallel
rendering with a second framebuffer are not configured.

If a transfer fails or exceeds 100 ms, the driver stops in `Error_Handler()`.
Inspect `s_panel_debug.refresh_status` and `s_panel_debug.refresh_count` in GDB
to distinguish refresh failures from RTOS stack or allocation failures.

The built-in LVGL allocator keeps its 64 KiB pool in `.lvgl_pool`, using
`LV_ATTRIBUTE_LARGE_RAM_ARRAY` in `Middlewares/lv_conf.h`. The active flash
linker script, `STM32F769NIHX_FLASH.ld`, places this section in `RAM_D2`
(SRAM1/SRAM2), after `.dma_buffer`, with 8-byte alignment. It is `NOLOAD`:
`lv_mem_init()`, called by `lv_init()`, initializes the allocator metadata
without requiring startup zeroing of the pool. Check `Debug/perfect_pop.map`
to inspect the internal RAM sections and the separate SDRAM framebuffer.

The display task has an 8 KiB stack; the Debug build's first label-rendering
call chain requires about 4 KiB before exception/context overhead. FreeRTOS has
a separate 32 KiB heap to cover task stacks, task control blocks, and kernel
objects, including the UART upload task's 2 KiB stack. These sizes are also
saved in `perfect_pop.ioc`.

Inspect `g_display_stack_min_free_bytes` in GDB after rendering to see the
display task's minimum unused stack in bytes. Stack-overflow checking (method
2) and the allocation-failure hook are enabled. The hook functions currently
contain only CubeMX-generated placeholders, so they do not record or halt on
failures.
Overflow checks run at context switches and cannot catch every overwrite
before corruption occurs. `HAL_GetTick` remains the LVGL tick callback: TIM6
maintains its millisecond counter independently of the FreeRTOS SysTick.

Under **Project Properties > C/C++ Build > Settings > MCU/MPU GCC Compiler >
Include paths**, add these paths for each build configuration:

```text
"${workspace_loc:/${ProjName}/Middlewares/lvgl}"
"${workspace_loc:/${ProjName}/Middlewares/lvgl/include}"
"${workspace_loc:/${ProjName}/Middlewares/lvgl/include/lvgl}"
```

The root path supports `#include "lvgl.h"`; the other paths support the headers
in this LVGL checkout. Apply the same paths to any folder with its own compiler
settings, particularly `Core`. Assembler paths alone do not affect C compilation.

Compile the LVGL sources under `Middlewares/lvgl/src`. Use **Resource
Configurations > Exclude from Build** to exclude `tests`, `examples`, `demos`,
`env_support`, `scripts`, and the other directories outside `src` within LVGL.
Also exclude `src/libs/thorvg`, since ThorVG is disabled in this configuration.
Refresh the project and clean/rebuild after changing the source selection.

If the compiler still builds files under `lvgl/tests`, check the exclusions in
the running IDE. Disabling demos/examples in `lv_conf.h` does not exclude source
files from CubeIDE's build. In particular, the LVGL tests contain their own
`main()` functions and platform dependencies and must be excluded separately.

When `.cproject` is edited externally while CubeIDE is open, the IDE can retain
its previous settings and regenerate `Debug/makefile` with the old source list.
F5 refresh alone may not reload those settings. Close CubeIDE before applying
external project-setting changes, then reopen it and use **Project > Clean**
followed by **Build Project**. Alternatively, apply the exclusions and include
paths through the running IDE's property dialogs. Do not edit the generated
makefiles as the fix; CubeIDE will regenerate them.

CubeIDE's `.cproject` file is ignored by this repository, so these IDE settings
must be recreated when importing a fresh checkout. The current LVGL submodule
identifies itself as `10.0.0-dev`; use its bundled template and matching APIs.

The FT6X06 touchscreen driver lives in `Middlewares/stm32-ft6x06`. Keep the
application configuration at `Middlewares/ft6x06_conf.h` so the submodule stays
unchanged. Add `../Middlewares` and `../Middlewares/stm32-ft6x06` to the C compiler
include paths in Debug and Release, including the Debug `Core` folder override.
The first path exposes the configuration header; the second exposes `ft6x06.h`.
The `Middlewares` source entry includes both `ft6x06.c` and `ft6x06_reg.c` in the
build. `FT6X06_TS_Drv_t` is the driver-table type; `FT6X06_TS_Driver` is the
driver table exported by ST.

## Local audio recording controls

The microphone capture task initializes the module and waits for an explicit
Start command. At the nominal 48 kHz rate, `AUDIO_RECORDING_TIME_LIMIT_S` in
`Core/Src/pp_audio_buffer_config.h` sets the limit to 30 seconds: 1,440,000 signed
16-bit mono samples, or 2,880,000 bytes. The existing DFSDM-to-PCM conversion is
preserved. The DSP queue and playback path are disconnected from capture.

`pdmRecordingBuffer` is in the `.sdram_audio` NOLOAD section at `0xC0200000`,
after the display reservation. FMC is initialized before capture begins.
Only the prefix identified by `pdmRecordingStatus.sample_count` is valid;
the rest of this NOLOAD buffer is not initialized. Inspect these in GDB:

- `pdmRecordingStatus.state`: `PDM_RECORDING_IDLE` initially, then
  `PDM_RECORDING_ACTIVE` while capturing. It becomes `PDM_RECORDING_COMPLETE`
  at the limit, `PDM_RECORDING_STOPPED` on a manual stop, or
  `PDM_RECORDING_OVERRUN` / `PDM_RECORDING_ERROR` on failure.
- `pdmRecordingStatus.sample_count`: reaches 1,440,000 on normal completion.
- `pdmRecordingStatus.overrun_count`: zero on successful completion; increments
  if capture misses a DMA half or the DFSDM reports a regular overrun.
- `audioFilterErrorCode`: the HAL's DFSDM/DMA error code, if any.
- `pdmRecordingStatus.pending_command`: the accepted command being processed;
  `PDM_RECORDING_COMMAND_NONE` means no command is pending.

Include `Core/Src/pp_pdm.h` to use the public interface:

```c
pdm_recording_result_t pdm_recording_start(void);
pdm_recording_result_t pdm_recording_stop(void);
pdm_recording_result_t pdm_recording_clear(void);
pdm_recording_status_t pdm_recording_get_status(void);
```

Commands are asynchronous. `PDM_RECORDING_OK` means accepted, not finished;
poll `pdm_recording_get_status()` to observe completion. Commands return
`NOT_READY` before module initialization, `BUSY` while another command is
pending (or Start is requested during capture), and `INVALID_STATE` for Clear
during capture. They must be called from task context, including LVGL event
callbacks; GPIO/DMA ISRs must not call them. Status snapshots are safe from
tasks and ISRs and should be used instead of reading separate globals.

Start begins a new recording at sample zero and resets the sample/overrun
counters, discarding the previous recording's valid prefix. Stop preserves
stored samples, omitting any DMA half not yet committed. Stopping an inactive
capture is a successful no-op. Clear requires DMA to be stopped, physically
zeros the complete audio buffer, and resets status to IDLE. Clearing is split
into 4 KiB chunks with task delays so the display can continue running; status
is CLEARING while this happens. If stopping DMA fails, Clear stays rejected
until a successful Stop or a board reset.

The example in `Core/Src/pp_display_control.c` replaces the demo counter button
with Start/Stop, Clear and Upload buttons and displays capture/transfer state,
samples and overruns.
It uses the public API from LVGL callbacks and polls status in the display task.

The **Live streaming** checkbox selects the capture mode. Unchecked (the
default), Start/Stop controls buffered recording. Checked, **Start stream**
starts the UART handshake and **Stop stream** stops live capture and drains
the queued samples. Clear/Upload are disabled in live mode; mode changes are
disabled while capture, clearing, or a transfer is active. The status shows
host readiness, captured/sent samples, overruns and transfer errors.

For an example without touching the screen, set
`AUDIO_RECORDING_STARTUP_TEST` to `1U` in `pp_audio_buffer_config.h`.
`StartDefaultTask()` in `main.c` then explicitly calls `pdm_recording_start()`
once the module is ready. This option is disabled by default; the capture
module itself never starts recording automatically.

DMA callbacks notify the capture task immediately. The task checks callback
sequence and DMA position before and after copying each completed half. It
stops on the first detected overwrite/overrun and retains the valid prefix.
Normal completion stops DMA as well, so samples remain available until Clear,
the next Start, or reset. Pausing execution in the debugger while DMA continues
may cause an overrun. UART commands for controlling capture are not implemented.

## Upload a recording to the PC

Install `pyserial` if necessary, then start the passive receiver **before**
pressing Upload on the device:

```sh
python3 -m pip install pyserial
python3 tools/serial_receiver/receive_recording.py \
  --port /dev/ttyACM0 --baud 1500000 --output-dir captures
```

Record audio, stop manually or wait for the 30-second limit, then press
**Upload audio**. Nonempty COMPLETE and STOPPED recordings are accepted.
Start/Clear are blocked during the transfer so samples cannot change under the
sender. The display shows transfer progress. A full recording takes roughly
20 seconds to send at the configured 1.5 Mbaud, 8N1.

The PC sends no commands or acknowledgements. The device sends START, CONFIG,
DATA and END messages. CONFIG supplies the sample rate, sample format, number
of samples and capture reason. Packet sequence/CRC checks plus a final sample
count and whole-recording CRC prevent incomplete uploads from being accepted
as complete WAV files. Invalid/incomplete files retain a `.wav.part` suffix.

Valid recordings are saved as timestamped `.wav` files in `captures/`. The
receiver keeps waiting for further uploads; use `--once` to exit after one
successful recording. `--timeout` sets the active-transfer idle timeout
(default 5 seconds); waiting for START is indefinite.

Device text **Sent** means UART transmission finished; the passive host alone
can confirm that a WAV was saved. Samples remain in SDRAM after success or
failure, so the same recording can be uploaded again. The host cannot remotely
start/stop capture; the touchscreen initiates these operations.

Firmware clients use `uart_upload_recording()` and `uart_upload_get_status()`
from `Core/Src/pp_uart.h`. A task-context request returns OK when queued; status
provides state, sent/total sample counts, transfer identifier and errors. The
UART task stages packets in DMA-accessible SRAM, waits for DMA/TC completion,
and releases the recording read lease on completion/failure. Existing integer
diagnostic send APIs remain available but are serialized against uploads.
The existing serial plotter/console reader continue to use their legacy frame
format; use `receive_recording.py` for buffered WAV upload and live streaming.

## Live audio streaming

Start the same receiver shown above, select **Live streaming** on the device,
and press **Start stream**. START carries a live-mode flag; CONFIG announces
48 kHz, signed 16-bit mono PCM and the maximum capture size. The PC validates
CONFIG, opens its output file, then sends HOST_READY. Only then does the
device start microphone DMA. The host repeats READY every 500 ms while receiving.
The device waits up to 5 seconds for initial readiness and aborts if no READY
arrives for 2 seconds during the stream. This detects a stopped/disconnected
receiver; it is not an acknowledgement of individual audio packets.

Live samples use an 8192-sample (16 KiB, about 171 ms at 48 kHz) internal RAM
queue, with 512-sample UART packets. Existing SDRAM audio and recording status
are preserved. Live Start/Clear/upload are mutually exclusive with buffered
operations. Capture stops automatically at `AUDIO_RECORDING_TIME_LIMIT_S`
(currently 30 seconds), or when **Stop stream** is pressed. Stop also cancels
the initial host wait. The final queued samples are transmitted before END;
END contains the actual sample count, which can be below the CONFIG limit.
Stopping before capture begins produces an empty WAV if the receiver is present.

Successful streams become timestamped `live_*.wav` files. Capture/queue
overruns and UART errors abort streaming; failed transfers retain `.wav.part`
files. Live audio is not retained for a later retry. No packet acknowledgements,
retransmission, or new frame-drop reporting mechanism are implemented; the
existing protocol integrity checks are reused.

At 48 kHz the PCM payload is 96,000 bytes/s; framing brings this to about
98,250 bytes/s (982,500 bit/s at 8N1), within the configured 1.5 Mbaud rate.
The queue absorbs short scheduling delays, but actual adapter throughput,
display coexistence and sustained lossless capture require target validation.
The existing DSP path remains disconnected as described above.

Task-context clients use `uart_live_start()` / `uart_live_stop()` and
`uart_upload_get_status()` (`live`, `host_ready`, state, progress, error).
`pdm_live_get_status()` exposes capture state/count/overruns separately from
the retained recording. The UART worker owns the PDM live reservation and
uses the existing circular RX DMA for READY messages.

Wire format: `tools/serial_receiver/PROTOCOL.md`. Automated sender/receiver
tests: `tools/uart_upload_test/README.md`.

Plot a saved WAV recording as a spectrogram (requires NumPy and Matplotlib,
already listed in `tools/serial_receiver/requirements.txt`):

```sh
python3 tools/serial_receiver/plot_spectrogram.py captures/recording_example.wav
```

The sample rate is read from the WAV header. Use `--max-frequency 10000` to
limit the frequency axis, `--fft-size 1024` to change the FFT window, or
`--output spectrogram.png` to save the plot instead of opening a window.

Host tests for the capture task are documented in
`tools/pdm_recording_test/README.md`. Physical SDRAM access and real-time capture
still need validation on the board.
