import sys; sys.path.insert(0,"scripts"); import build_guest_shim as b
b.OUT=b.OUT.with_name("IPAShim-staged.dylib"); print(b.build() if hasattr(b,"build") else dir(b))
