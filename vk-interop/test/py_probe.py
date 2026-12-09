import sys, importlib.util

print("python", sys.version.split()[0])
print("exec", sys.executable)
for mod in ("pip", "pypdf", "fitz", "pdfminer"):
    spec = importlib.util.find_spec(mod)
    print(f"{mod}: {'yes' if spec else 'no'}")
