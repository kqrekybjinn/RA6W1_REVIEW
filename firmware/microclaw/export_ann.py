"""Export the frozen v45 INT8 ANN and verify all five logits with LiteRT."""
from pathlib import Path
import json, subprocess, sys, tempfile
import numpy as np
from ai_edge_litert.interpreter import Interpreter, OpResolverType

root = Path(sys.argv[1])
board = root / "reports/v45_board"
stem = board / "icps2024_embedded_ann"
ref = np.load(str(stem) + "_reference.npz")
model = Interpreter(model_path=str(stem)+".tflite", experimental_op_resolver_type=OpResolverType.BUILTIN_REF)
model.allocate_tensors()
details = model.get_tensor_details()
lines = ["/* Generated from v45 by export_ann.py. */"]
def array(name, values, dtype="int8_t"):
    flat = values.reshape(-1)
    lines.append(f"static const {dtype} {name}[] = {{")
    for j in range(0, len(flat), 16):
        lines.append("    " + ",".join(map(str, flat[j:j+16])) + ",")
    lines.append("};")

for j, (a,w,b,out,shape) in enumerate([(0,6,5,7,(64,4)),(7,4,3,8,(32,64)),(8,2,1,9,(5,32))]):
    weights = model.get_tensor(w)
    q = details[w]["quantization_parameters"]
    assert weights.shape == shape and not np.any(q["zero_points"])
    scale, zero = details[a]["quantization"]
    dest, offset = details[out]["quantization"]
    assert offset == (-128,-128,59)[j]
    bias = model.get_tensor(b) - zero * weights.sum(axis=1)
    mult, shift = np.frexp(q["scales"].astype(float)*scale/dest)
    assert np.all((-31 < shift) & (shift <= -2))
    array(f"w{j}",weights,"int16_t")
    array(f"b{j}",bias,"int32_t")
    array(f"m{j}",np.floor(mult*2**31+0.5).astype(int),"int32_t")
    array(f"s{j}",-shift)
array("samples",ref["input"])
golden = []
for row in ref["input"].reshape(50,4):
    model.set_tensor(0,row[None,:])
    model.invoke()
    golden.append(model.get_tensor(9)[0])
np.testing.assert_array_equal(golden,ref["logits"].reshape(50,5))
array("expected",np.asarray(golden))
header = "\n".join(lines)+"\n"
test = np.load(root/"data/dual_string_v45/test.npz")
stats = json.loads((root/"runs/remote_gpu_v45_refits_s4000/scoring_inputs/refit_manifest.json").read_text())["statistics"]["raw"]
scale,zero = details[0]["quantization"]
x = (test["raw"][:,:,-1]-np.float32(stats["mean"]))/np.float32(stats["std"])
inputs = np.clip(np.rint(x/scale+zero),-128,127).astype(np.int8)
outputs = []
for row in inputs:
    model.set_tensor(0,row[None,:])
    model.invoke()
    outputs.append(model.get_tensor(9)[0])
with tempfile.TemporaryDirectory() as tmp:
    d = Path(tmp)
    (d/"ann_data.h").write_text(header)
    (d/"ann.h").write_bytes(Path(__file__).with_name("ann.h").read_bytes())
    (d/"test.c").write_text('''#include <stdio.h>
#include "ann.h"
int main(void) {
    int8_t x[4], y[5];
    while (scanf("%hhd%hhd%hhd%hhd",x,x+1,x+2,x+3)==4) {
        ann(x,y);
        for(int j=0;j<5;j++) printf("%d ",y[j]);
    }
}''')
    subprocess.run([sys.argv[2],"-O3","test.c","-o","test.exe"],cwd=d,check=True)
    run = subprocess.run([d/"test.exe"],input=" ".join(map(str,inputs.flatten())),text=True,capture_output=True,check=True)
    got = np.fromstring(run.stdout,sep=" ",dtype=int).reshape(-1,5)
    np.testing.assert_array_equal(got,outputs)
    print("Exact windows:",len(got),"correct classes:",sum(got.argmax(1)==test["y"].ravel()))
Path(__file__).with_name("ann_data.h").write_text(header)
