.. zephyr:code-sample:: tflite-voice-led
   :name: Voice-controlled LED

   Control an LED with spoken commands using TensorFlow Lite for Microcontrollers.

Overview
********

This sample demonstrates how to connect Zephyr's digital microphone API to a
TensorFlow Lite Micro keyword-spotting model. On the STM32F769I-DISCO, it
captures 16 kHz, 16-bit mono PCM from an on-board digital microphone and runs
the Micro Speech audio preprocessor and classifier on the board.

Say **yes** to turn on the red user LED or **no** to turn it off. Silence,
unrecognized audio, and predictions below 80% confidence leave the LED in its
current state. The sample uses the on-board microphone and LED. It needs no
external hardware or network connection at runtime.

Building and running
********************

From the west workspace root, enable and fetch the optional ``tflite-micro``
project. Enable the project even if its source is already present in the
workspace. The build uses the models from the revision pinned in the manifest.

.. code-block:: console

   west config --local manifest.project-filter -- +tflite-micro
   west update tflite-micro

Build and flash the live microphone demo:

.. zephyr-app-commands::
   :zephyr-app: samples/modules/tflite-micro/voice_led
   :board: stm32f769i_disco
   :build-dir: voice_led_f769
   :goals: build flash

Open the board's serial console. When it prints ``Say YES or NO``, speak a
command and watch the red user LED. The console reports each LED state change
and the model's confidence.

Fixture test in QEMU
********************

The QEMU variant feeds pinned Micro Speech recordings through the same
preprocessor and classifier and checks the emulated GPIO. It expects **yes**
to turn on the LED, silence and noise to leave it on, and **no** to turn it off.
This test uses recorded samples and does not require microphone input.

.. zephyr-app-commands::
   :zephyr-app: samples/modules/tflite-micro/voice_led
   :board: mps2/an386
   :build-dir: voice_led_qemu
   :gen-args: -DVOICE_LED_SELF_TEST=ON
   :goals: build run

The console prints ``Voice LED fixtures passed`` after all four GPIO checks
complete.
