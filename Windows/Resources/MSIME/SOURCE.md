# Local contextual correction assets

The ONNX-format model and original metadata are byte-identical to
the Mac contextual-correction integration in Attiv/xmjd_ios at f7c5d6c501.
The Apache-2.0 license and corpus attributions accompany these files. The
vocab.tsv file lists the decimal Unicode scalar and original token index
for each one-scalar entry of the original vocab.json. Special tokens retain
their original indices: unknown is 1 and beginning of sequence is 2.

The Windows Lua pool/ranker adapt the Mac correction improvements at
`01b74c2d94e2`: one-extra-key variants, an exact-match baseline, bounded
context learning and up to two suggestions for normal codes. The Windows
async worker and stricter opt-in two-key policy remain in place.

Windows builds obtain Microsoft ONNX Runtime 1.24.3 CPU binaries from NuGet
using the SHA-256 pinned in Windows/cmake/PrepareMsime.cmake. Its license and
third-party notices are installed beside the binaries.
