"""Builds a tiny 8-bit TFLite model (one convolution) used to check whether the Hexagon DSP works at all."""
import numpy as np
import tensorflow as tf

inp = tf.keras.Input(shape=(64, 64, 3))
x = tf.keras.layers.Conv2D(16, 3, padding="same", activation="relu")(inp)
x = tf.keras.layers.Conv2D(1, 3, padding="same")(x)
model = tf.keras.Model(inp, x)

def rep():
    for _ in range(32):
        yield [np.random.rand(1, 64, 64, 3).astype(np.float32)]

conv = tf.lite.TFLiteConverter.from_keras_model(model)
conv.optimizations = [tf.lite.Optimize.DEFAULT]
conv.representative_dataset = rep
conv.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
conv.inference_input_type = tf.uint8
conv.inference_output_type = tf.uint8
open("android/app/src/main/assets/dsp_probe.tflite", "wb").write(conv.convert())
print("probe model written")
