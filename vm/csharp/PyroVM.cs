// ============================================================
//  Pyro C# VM — Execution Engine for .pyro Bytecode
//
//  C# / .NET implementation of the Pyro VM stack machine.
//  Loads and executes .pyro bytecode containers with parity
//  to the Go, C and C++ VM engines.
// ============================================================
using System;
using System.Collections;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;

namespace PyroVM;

public enum ValueKind {
    Int,
    Float,
    Bool,
    Str,
    Null,
    Array,
    Map,
    Func
}

public class Value {
    public ValueKind Kind;
    public long I;
    public double F;
    public bool B;
    public string S;
    public List<Value> Arr;
    public Dictionary<string, (Value Key, Value Val)> Map;
    public int FnIdx;
    public List<Value> Captures;

    public static readonly Value Null = new Value { Kind = ValueKind.Null };

    public static Value FromInt(long val) => new Value { Kind = ValueKind.Int, I = val };
    public static Value FromFloat(double val) => new Value { Kind = ValueKind.Float, F = val };
    public static Value FromBool(bool val) => new Value { Kind = ValueKind.Bool, B = val };
    public static Value FromStr(string val) => new Value { Kind = ValueKind.Str, S = val ?? "" };
    public static Value FromArray(List<Value> arr) => new Value { Kind = ValueKind.Array, Arr = arr ?? new List<Value>() };
    public static Value FromMap(Dictionary<string, (Value Key, Value Val)> map) =>
        new Value { Kind = ValueKind.Map, Map = map ?? new Dictionary<string, (Value, Value)>() };
    public static Value FromFunc(int fnIdx, List<Value> cap = null) =>
        new Value { Kind = ValueKind.Func, FnIdx = fnIdx, Captures = cap };

    public bool IsTruthy() {
        return Kind switch {
            ValueKind.Null => false,
            ValueKind.Bool => B,
            ValueKind.Int => I != 0,
            ValueKind.Float => F != 0.0,
            ValueKind.Str => !string.IsNullOrEmpty(S),
            ValueKind.Array => true,
            ValueKind.Map => true,
            ValueKind.Func => true,
            _ => false
        };
    }

    public static string FormatFloat(double d) {
        if (double.IsNaN(d)) return "NaN";
        if (double.IsPositiveInfinity(d)) return "+Inf";
        if (double.IsNegativeInfinity(d)) return "-Inf";
        if (d == 0.0 && BitConverter.DoubleToInt64Bits(d) < 0) return "-0"; if (d == Math.Floor(d) && Math.Abs(d) < 1e15)
            return ((long)d).ToString(CultureInfo.InvariantCulture);
        return d.ToString("R", CultureInfo.InvariantCulture);
    }

    public override string ToString() {
        switch (Kind) {
            case ValueKind.Null: return "null";
            case ValueKind.Bool: return B ? "true" : "false";
            case ValueKind.Int: return I.ToString(CultureInfo.InvariantCulture);
            case ValueKind.Float: return FormatFloat(F);
            case ValueKind.Str: return S;
            case ValueKind.Array: {
                var parts = new List<string>();
                foreach (var v in Arr) parts.Add(v.ToString());
                return "[" + string.Join(", ", parts) + "]";
            }
            case ValueKind.Map: {
                var keys = new List<string>(Map.Keys);
                keys.Sort(StringComparer.Ordinal);
                var parts = new List<string>();
                foreach (var k in keys) parts.Add(Map[k].Key.ToString() + ": " + Map[k].Val.ToString());
                return "{" + string.Join(", ", parts) + "}";
            }
            case ValueKind.Func: return $"<fn {FnIdx}>";
            default: return "null";
        }
    }

    public bool IsEqual(Value other) {
        if (other == null) return Kind == ValueKind.Null;
        if (Kind == ValueKind.Int && other.Kind == ValueKind.Int) return I == other.I;
        if (Kind == ValueKind.Float && other.Kind == ValueKind.Float) return F == other.F;
        if (Kind == ValueKind.Int && other.Kind == ValueKind.Float) return (double)I == other.F;
        if (Kind == ValueKind.Float && other.Kind == ValueKind.Int) return F == (double)other.I;
        if (Kind != other.Kind) return false;
        switch (Kind) {
            case ValueKind.Null: return true;
            case ValueKind.Bool: return B == other.B;
            case ValueKind.Str: return S == other.S;
            case ValueKind.Array: return ReferenceEquals(Arr, other.Arr);
            case ValueKind.Map: return ReferenceEquals(Map, other.Map);
            case ValueKind.Func: return FnIdx == other.FnIdx;
            default: return false;
        }
    }
}

public class FuncInfo {
    public string Name;
    public uint Entry;
    public byte NParams;
    public ushort NLocals;
}

public class DebugEntry {
    public uint PC;
    public uint Line;
}

public struct Frame {
    public int RetPC;
    public int LocalsBase;
    public int NLocals;
    public int Fn;
}

public struct Handler {
    public int CatchPC;
    public int SP;
    public int FP;
    public int Slot;
}

public class Program {
    public List<Value> Consts = new();
    public List<FuncInfo> Funcs = new();
    public ushort EntryFn;
    public byte[] Code;
    public List<DebugEntry> Dbg = new();
    public Dictionary<string, byte[]> Assets = new();
    public bool Sandboxed;
}

public class VM {
    private const int STACK_MAX = 65536;
    private const int FRAME_MAX = 4096;
    private const int HANDLER_MAX = 4096;

    private readonly Program _prog;
    private readonly Value[] _stack = new Value[STACK_MAX];
    private int _sp = 0;
    private readonly Value[] _locals = new Value[STACK_MAX];
    private readonly Frame[] _frames = new Frame[FRAME_MAX];
    private int _fp = 0;
    private readonly Handler[] _handlers = new Handler[HANDLER_MAX];
    private int _hp = 0;
    private readonly List<Value> _globals = new();
    private int _pc = 0;

    private static readonly Random _rng = new();
    private static long _nextSyncId = 0;
    private static readonly ConcurrentDictionary<long, Task<(Value Res, string Err)>> _threads = new();
    private static readonly ConcurrentDictionary<long, BlockingCollection<Value>> _chans = new();
    private static readonly ConcurrentDictionary<long, object> _mutexes = new();
    private sealed class VmSurface {
        public readonly int W, H;
        public readonly uint[] Pix;
        public readonly float[] ZBuf;
        public VmSurface(int w, int h) {
            W = w < 1 ? 1 : w;
            H = h < 1 ? 1 : h;
            int n = W * H;
            Pix = new uint[n];
            ZBuf = new float[n];
            Array.Fill(ZBuf, float.PositiveInfinity);
        }
    }

    private static readonly ConcurrentDictionary<long, long[]> _atomics = new();
    private static readonly ConcurrentDictionary<long, double[]> _fbufs = new();
    private static readonly ConcurrentDictionary<long, VmSurface> _surfs = new();
    private static readonly System.Diagnostics.Stopwatch _monoSw = System.Diagnostics.Stopwatch.StartNew();
    private static readonly object _printLock = new();

    private static double AsDbl(Value v) => v.Kind == ValueKind.Float ? v.F : (double)v.I;

    private static uint BlendARGB(uint dst, uint src) {
        uint sa = (src >> 24) & 0xFF;
        if (sa == 255) return src;
        if (sa == 0) return dst;
        uint inv = 255 - sa;
        uint sr = (src >> 16) & 0xFF, sg = (src >> 8) & 0xFF, sb = src & 0xFF;
        uint dr = (dst >> 16) & 0xFF, dg = (dst >> 8) & 0xFF, db = dst & 0xFF, da = (dst >> 24) & 0xFF;
        uint orr = (sr * sa + dr * inv + 127) / 255;
        uint og = (sg * sa + dg * inv + 127) / 255;
        uint ob = (sb * sa + db * inv + 127) / 255;
        uint oa = sa + (da * inv + 127) / 255;
        if (oa > 255) oa = 255;
        return (oa << 24) | (orr << 16) | (og << 8) | ob;
    }

    private static Value CloneValue(Value v) {
        if (v == null) return Value.Null;
        if (v.Kind == ValueKind.Array && v.Arr != null) {
            var copy = new List<Value>(v.Arr.Count);
            foreach (var item in v.Arr) copy.Add(CloneValue(item));
            return Value.FromArray(copy);
        }
        if (v.Kind == ValueKind.Map && v.Map != null) {
            var copy = new Dictionary<string, (Value Key, Value Val)>(v.Map.Count);
            foreach (var kv in v.Map) copy[kv.Key] = (CloneValue(kv.Value.Key), CloneValue(kv.Value.Val));
            return Value.FromMap(copy);
        }
        if (v.Kind == ValueKind.Func && v.Captures != null) {
            var copy = new List<Value>(v.Captures.Count);
            foreach (var item in v.Captures) copy.Add(CloneValue(item));
            return Value.FromFunc(v.FnIdx, copy);
        }
        return v;
    }

    private readonly string[] _overrideArgs;
    private readonly bool _childMode;
    private readonly TextWriter _outWriter;
    private readonly StringBuilder _errCapture;

    private class ChildExitException : Exception {
        public int Code { get; }
        public ChildExitException(int code) { Code = code; }
    }

    public VM(Program prog, string[] overrideArgs = null, bool childMode = false,
              TextWriter outWriter = null, StringBuilder errCapture = null, List<Value> initGlobals = null) {
        _prog = prog;
        _overrideArgs = overrideArgs;
        _childMode = childMode;
        _outWriter = outWriter ?? Console.Out;
        _errCapture = errCapture;
        if (initGlobals != null) {
            foreach (var g in initGlobals) _globals.Add(CloneValue(g));
        }
    }

    private void Fatal(string msg) {
        if (_errCapture != null) {
            _errCapture.Append(msg);
        } else {
            Console.Error.WriteLine("[Pyro VM] " + msg);
            PrintStackTrace();
        }
        if (_childMode) throw new ChildExitException(1);
        Environment.Exit(1);
    }

    private void PrintStackTrace() {
        if (_prog.Dbg == null || _prog.Dbg.Count == 0) return;
        Console.Error.WriteLine("  stack trace (most recent first):");
        for (int i = _fp - 1; i >= 0; i--) {
            var fr = _frames[i];
            string name = (fr.Fn >= 0 && fr.Fn < _prog.Funcs.Count) ? _prog.Funcs[fr.Fn].Name : "?";
            uint currentPC = (uint)((i == _fp - 1) ? _pc : fr.RetPC);
            int line = GetLineNumber(currentPC);
            Console.Error.WriteLine($"    at {name} (line {line})");
        }
    }

    private int GetLineNumber(uint targetPC) {
        int line = 0;
        foreach (var entry in _prog.Dbg) {
            if (entry.PC <= targetPC) line = (int)entry.Line;
            else break;
        }
        return line;
    }

    private bool RaiseException(Value v) {
        if (_hp == 0) return false;
        var h = _handlers[--_hp];
        _sp = h.SP;
        _fp = h.FP;
        if (h.Slot != 0xFFFF) {
            int locIdx = _frames[_fp - 1].LocalsBase + h.Slot;
            _locals[locIdx] = v;
        }
        _pc = h.CatchPC;
        return true;
    }

    private static ushort ReadU16(byte[] code, ref int pc) {
        ushort val = (ushort)(code[pc] | (code[pc + 1] << 8));
        pc += 2;
        return val;
    }

    private static int ReadI32(byte[] code, ref int pc) {
        int val = (int)(code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24));
        pc += 4;
        return val;
    }

    private static uint ReadU32(byte[] code, ref int pc) {
        uint val = (uint)(code[pc] | (code[pc + 1] << 8) | (code[pc + 2] << 16) | (code[pc + 3] << 24));
        pc += 4;
        return val;
    }

    private int JumpTo(int currentPC, int rel, int codeLen) {
        long dest = (long)currentPC + rel;
        if (dest < 0 || dest > codeLen) {
            Fatal("malformed .pyro: jump target outside the code section");
        }
        return (int)dest;
    }

    public void Run() {
        RunEntry(_prog.EntryFn, null);
    }

    public Value RunEntry(int entryFn, List<Value> initArgs) {
        if (_prog.Funcs.Count == 0) return Value.Null;
        var mainFn = _prog.Funcs[entryFn];
        for (int i = 0; i < mainFn.NLocals; i++) {
            _locals[i] = Value.Null;
        }
        if (initArgs != null) {
            int nc = Math.Min(initArgs.Count, mainFn.NLocals);
            for (int i = 0; i < nc; i++) _locals[i] = initArgs[i];
        }
        _frames[0] = new Frame { RetPC = -1, LocalsBase = 0, NLocals = mainFn.NLocals, Fn = entryFn };
        _fp = 1;
        _pc = (int)mainFn.Entry;
        _hp = 0;
        _sp = 0;

        byte[] code = _prog.Code;
        int codelen = code.Length;

        while (true) {
            if ((uint)_pc >= (uint)codelen) {
                Fatal("malformed .pyro: execution ran past the end of the code");
            }
            if (_sp > STACK_MAX - 4) {
                Fatal("malformed .pyro: value stack overflow");
            }

            byte op = code[_pc++];

            switch (op) {
                case 0x00: // opHALT
                    return Value.Null;

                case 0x01: { // opCONST
                    ushort idx = ReadU16(code, ref _pc);
                    if (idx >= _prog.Consts.Count) Fatal("malformed .pyro: constant index out of range");
                    _stack[_sp++] = _prog.Consts[idx];
                    break;
                }

                case 0x02: // opTRUE
                    _stack[_sp++] = Value.FromBool(true);
                    break;

                case 0x03: // opFALSE
                    _stack[_sp++] = Value.FromBool(false);
                    break;

                case 0x04: // opNULL
                    _stack[_sp++] = Value.Null;
                    break;

                case 0x05: // opPOP
                    _sp--;
                    break;

                case 0x06: { // opLOAD
                    ushort slot = ReadU16(code, ref _pc);
                    _stack[_sp++] = _locals[_frames[_fp - 1].LocalsBase + slot];
                    break;
                }

                case 0x07: { // opSTORE
                    ushort slot = ReadU16(code, ref _pc);
                    _locals[_frames[_fp - 1].LocalsBase + slot] = _stack[--_sp];
                    break;
                }

                case 0x76: { // opGETGLOBAL
                    ushort slot = ReadU16(code, ref _pc);
                    _stack[_sp++] = (slot < _globals.Count) ? _globals[slot] : Value.Null;
                    break;
                }

                case 0x77: { // opSETGLOBAL
                    ushort slot = ReadU16(code, ref _pc);
                    while (_globals.Count <= slot) _globals.Add(Value.Null);
                    _globals[slot] = _stack[--_sp];
                    break;
                }

                case 0x10: { // opADD
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    if (a.Kind == ValueKind.Str || b.Kind == ValueKind.Str) {
                        _stack[_sp++] = Value.FromStr(a.ToString() + b.ToString());
                    } else if (a.Kind == ValueKind.Float || b.Kind == ValueKind.Float) {
                        double fa = (a.Kind == ValueKind.Float) ? a.F : (double)a.I;
                        double fb = (b.Kind == ValueKind.Float) ? b.F : (double)b.I;
                        _stack[_sp++] = Value.FromFloat(fa + fb);
                    } else {
                        long ires;
                        try { ires = checked(a.I + b.I); }
                        catch (OverflowException) {
                            string msg = "[Cryo Security] Overflow: integer addition";
                            if (!RaiseException(Value.FromStr(msg))) Fatal(msg);
                            break;
                        }
                        _stack[_sp++] = Value.FromInt(ires);
                    }
                    break;
                }

                case 0x11: { // opSUB
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    if (a.Kind == ValueKind.Float || b.Kind == ValueKind.Float) {
                        double fa = (a.Kind == ValueKind.Float) ? a.F : (double)a.I;
                        double fb = (b.Kind == ValueKind.Float) ? b.F : (double)b.I;
                        _stack[_sp++] = Value.FromFloat(fa - fb);
                    } else {
                        long ires;
                        try { ires = checked(a.I - b.I); }
                        catch (OverflowException) {
                            string msg = "[Cryo Security] Overflow: integer subtraction";
                            if (!RaiseException(Value.FromStr(msg))) Fatal(msg);
                            break;
                        }
                        _stack[_sp++] = Value.FromInt(ires);
                    }
                    break;
                }

                case 0x12: { // opMUL
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    if (a.Kind == ValueKind.Float || b.Kind == ValueKind.Float) {
                        double fa = (a.Kind == ValueKind.Float) ? a.F : (double)a.I;
                        double fb = (b.Kind == ValueKind.Float) ? b.F : (double)b.I;
                        _stack[_sp++] = Value.FromFloat(fa * fb);
                    } else {
                        long ires;
                        try { ires = checked(a.I * b.I); }
                        catch (OverflowException) {
                            string msg = "[Cryo Security] Overflow: integer multiplication";
                            if (!RaiseException(Value.FromStr(msg))) Fatal(msg);
                            break;
                        }
                        _stack[_sp++] = Value.FromInt(ires);
                    }
                    break;
                }

                case 0x13: { // opDIV
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    if (a.Kind == ValueKind.Float || b.Kind == ValueKind.Float) {
                        double fa = (a.Kind == ValueKind.Float) ? a.F : (double)a.I;
                        double fb = (b.Kind == ValueKind.Float) ? b.F : (double)b.I;
                        _stack[_sp++] = Value.FromFloat(fa / fb);
                    } else {
                        if (b.I == 0) {
                            string msg = "[Cryo Security] DivByZero: integer division";
                            if (!RaiseException(Value.FromStr(msg))) Fatal(msg);
                            break;
                        }
                        if (a.I == long.MinValue && b.I == -1) {
                            string msg = "[Cryo Security] Overflow: INT64_MIN / -1";
                            if (!RaiseException(Value.FromStr(msg))) Fatal(msg);
                            break;
                        }
                        _stack[_sp++] = Value.FromInt(a.I / b.I);
                    }
                    break;
                }

                case 0x14: { // opMOD
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    if (b.I == 0) {
                        string msg = "[Cryo Security] DivByZero: modulo";
                        if (!RaiseException(Value.FromStr(msg))) Fatal(msg);
                        break;
                    }
                    if (a.I == long.MinValue && b.I == -1) {
                        _stack[_sp++] = Value.FromInt(0);
                        break;
                    }
                    _stack[_sp++] = Value.FromInt(a.I % b.I);
                    break;
                }

                case 0x15: { // opNEG
                    var a = _stack[_sp - 1];
                    if (a.Kind == ValueKind.Float) _stack[_sp - 1] = Value.FromFloat(-a.F);
                    else if (a.I == long.MinValue) {
                        _sp--;
                        string msg = "[Cryo Security] Overflow: integer negation";
                        if (!RaiseException(Value.FromStr(msg))) Fatal(msg);
                    } else _stack[_sp - 1] = Value.FromInt(-a.I);
                    break;
                }

                case 0x16: { // opBAND
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    _stack[_sp++] = Value.FromInt(a.I & b.I);
                    break;
                }

                case 0x17: { // opBOR
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    _stack[_sp++] = Value.FromInt(a.I | b.I);
                    break;
                }

                case 0x18: { // opBXOR
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    _stack[_sp++] = Value.FromInt(a.I ^ b.I);
                    break;
                }

                case 0x19: { // opSHL
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    _stack[_sp++] = Value.FromInt(a.I << (int)b.I);
                    break;
                }

                case 0x1A: { // opSHR
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    _stack[_sp++] = Value.FromInt(a.I >> (int)b.I);
                    break;
                }

                case 0x1B: { // opBNOT
                    var a = _stack[_sp - 1];
                    _stack[_sp - 1] = Value.FromInt(~a.I);
                    break;
                }

                case 0x20: { // opEQ
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    _stack[_sp++] = Value.FromBool(a.IsEqual(b));
                    break;
                }

                case 0x21: { // opNE
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    _stack[_sp++] = Value.FromBool(!a.IsEqual(b));
                    break;
                }

                case 0x22: { // opLT
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    if (a.Kind == ValueKind.Float || b.Kind == ValueKind.Float) {
                        double fa = (a.Kind == ValueKind.Float) ? a.F : (double)a.I;
                        double fb = (b.Kind == ValueKind.Float) ? b.F : (double)b.I;
                        _stack[_sp++] = Value.FromBool(fa < fb);
                    } else if (a.Kind == ValueKind.Str && b.Kind == ValueKind.Str) {
                        _stack[_sp++] = Value.FromBool(string.CompareOrdinal(a.S, b.S) < 0);
                    } else {
                        _stack[_sp++] = Value.FromBool(a.I < b.I);
                    }
                    break;
                }

                case 0x23: { // opGT
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    if (a.Kind == ValueKind.Float || b.Kind == ValueKind.Float) {
                        double fa = (a.Kind == ValueKind.Float) ? a.F : (double)a.I;
                        double fb = (b.Kind == ValueKind.Float) ? b.F : (double)b.I;
                        _stack[_sp++] = Value.FromBool(fa > fb);
                    } else if (a.Kind == ValueKind.Str && b.Kind == ValueKind.Str) {
                        _stack[_sp++] = Value.FromBool(string.CompareOrdinal(a.S, b.S) > 0);
                    } else {
                        _stack[_sp++] = Value.FromBool(a.I > b.I);
                    }
                    break;
                }

                case 0x24: { // opLE
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    if (a.Kind == ValueKind.Float || b.Kind == ValueKind.Float) {
                        double fa = (a.Kind == ValueKind.Float) ? a.F : (double)a.I;
                        double fb = (b.Kind == ValueKind.Float) ? b.F : (double)b.I;
                        _stack[_sp++] = Value.FromBool(fa <= fb);
                    } else if (a.Kind == ValueKind.Str && b.Kind == ValueKind.Str) {
                        _stack[_sp++] = Value.FromBool(string.CompareOrdinal(a.S, b.S) <= 0);
                    } else {
                        _stack[_sp++] = Value.FromBool(a.I <= b.I);
                    }
                    break;
                }

                case 0x25: { // opGE
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    if (a.Kind == ValueKind.Float || b.Kind == ValueKind.Float) {
                        double fa = (a.Kind == ValueKind.Float) ? a.F : (double)a.I;
                        double fb = (b.Kind == ValueKind.Float) ? b.F : (double)b.I;
                        _stack[_sp++] = Value.FromBool(fa >= fb);
                    } else if (a.Kind == ValueKind.Str && b.Kind == ValueKind.Str) {
                        _stack[_sp++] = Value.FromBool(string.CompareOrdinal(a.S, b.S) >= 0);
                    } else {
                        _stack[_sp++] = Value.FromBool(a.I >= b.I);
                    }
                    break;
                }

                case 0x26: { // opNOT
                    var a = _stack[_sp - 1];
                    _stack[_sp - 1] = Value.FromBool(!a.IsTruthy());
                    break;
                }

                case 0x30: { // opJMP
                    int rel = ReadI32(code, ref _pc);
                    _pc = JumpTo(_pc, rel, codelen);
                    break;
                }

                case 0x31: { // opJMPF
                    int rel = ReadI32(code, ref _pc);
                    var a = _stack[--_sp];
                    if (!a.IsTruthy()) _pc = JumpTo(_pc, rel, codelen);
                    break;
                }

                case 0x32: { // opJMPT
                    int rel = ReadI32(code, ref _pc);
                    var a = _stack[--_sp];
                    if (a.IsTruthy()) _pc = JumpTo(_pc, rel, codelen);
                    break;
                }

                case 0x40: { // opCALL
                    ushort fi = ReadU16(code, ref _pc);
                    byte argc = code[_pc++];
                    if (fi >= _prog.Funcs.Count) Fatal("malformed .pyro: function index out of range");
                    var fn = _prog.Funcs[fi];
                    int nextBase = _frames[_fp - 1].LocalsBase + _frames[_fp - 1].NLocals;
                    if (nextBase + fn.NLocals > STACK_MAX - 2) Fatal("malformed .pyro: locals stack overflow (runaway recursion?)");
                    for (int i = 0; i < fn.NLocals; i++) _locals[nextBase + i] = Value.Null;
                    int baseIdx = _sp - argc;
                    for (int i = 0; i < argc; i++) _locals[nextBase + i] = _stack[baseIdx + i];
                    _sp = baseIdx;
                    if (_fp > FRAME_MAX - 2) Fatal("malformed .pyro: call stack overflow (runaway recursion?)");
                    _frames[_fp++] = new Frame { RetPC = _pc, LocalsBase = nextBase, NLocals = fn.NLocals, Fn = fi };
                    _pc = (int)fn.Entry;
                    break;
                }

                case 0x41: { // opRET
                    var ret = _stack[--_sp];
                    if (_fp <= 0) Fatal("malformed .pyro: return with no frame to return to");
                    var fr = _frames[--_fp];
                    if (fr.RetPC < 0) return ret;
                    _pc = fr.RetPC;
                    _stack[_sp++] = ret;
                    break;
                }

                case 0x42: { // opPUSHFN
                    ushort fi = ReadU16(code, ref _pc);
                    _stack[_sp++] = Value.FromFunc(fi);
                    break;
                }

                case 0x44: { // opCLOSURE
                    ushort fi = ReadU16(code, ref _pc);
                    byte ncap = code[_pc++];
                    var cap = new List<Value>();
                    for (int i = 0; i < ncap; i++) cap.Add(_stack[_sp - ncap + i]);
                    _sp -= ncap;
                    _stack[_sp++] = Value.FromFunc(fi, cap);
                    break;
                }

                case 0x43: { // opCALLVALUE
                    byte argc = code[_pc++];
                    int baseIdx = _sp - argc;
                    var fnval = _stack[baseIdx - 1];
                    if (fnval.Kind != ValueKind.Func) Fatal("call of a non-function value");
                    int fi = fnval.FnIdx;
                    if (fi >= _prog.Funcs.Count) Fatal("malformed .pyro: function index out of range");
                    var fn = _prog.Funcs[fi];
                    int nextBase = _frames[_fp - 1].LocalsBase + _frames[_fp - 1].NLocals;
                    if (nextBase + fn.NLocals > STACK_MAX - 2) Fatal("malformed .pyro: locals stack overflow (runaway recursion?)");
                    for (int i = 0; i < fn.NLocals; i++) _locals[nextBase + i] = Value.Null;
                    int ncap = fnval.Captures != null ? fnval.Captures.Count : 0;
                    for (int i = 0; i < ncap; i++) _locals[nextBase + i] = fnval.Captures[i];
                    for (int i = 0; i < argc; i++) _locals[nextBase + ncap + i] = _stack[baseIdx + i];
                    _sp = baseIdx - 1;
                    if (_fp > FRAME_MAX - 2) Fatal("malformed .pyro: call stack overflow (runaway recursion?)");
                    _frames[_fp++] = new Frame { RetPC = _pc, LocalsBase = nextBase, NLocals = fn.NLocals, Fn = fi };
                    _pc = (int)fn.Entry;
                    break;
                }

                case 0x50: { // opPRINT
                    var v = _stack[--_sp];
                    lock (_printLock) { _outWriter.WriteLine(v.ToString()); }
                    break;
                }

                case 0x51: { // opASSERT
                    var cond = _stack[--_sp];
                    var msg = _stack[--_sp];
                    if (!cond.IsTruthy()) {
                        string err = "[Cryo Assert] " + msg.ToString();
                        if (!RaiseException(Value.FromStr(err))) Fatal(err);
                    }
                    break;
                }

                case 0x52: // opPRINTLN
                    _outWriter.WriteLine();
                    break;

                case 0x60: { // opNEWARR
                    ushort n = ReadU16(code, ref _pc);
                    if (n > _sp) Fatal("malformed .pyro: array literal larger than the stack");
                    var arr = new List<Value>();
                    int baseIdx = _sp - n;
                    for (int i = 0; i < n; i++) arr.Add(_stack[baseIdx + i]);
                    _sp = baseIdx;
                    _stack[_sp++] = Value.FromArray(arr);
                    break;
                }

                case 0x61: { // opNEWMAP
                    ushort n = ReadU16(code, ref _pc);
                    if (2 * n > _sp) Fatal("malformed .pyro: map literal larger than the stack");
                    var map = new Dictionary<string, (Value Key, Value Val)>();
                    int baseIdx = _sp - 2 * n;
                    for (int i = 0; i < n; i++) {
                        var k = _stack[baseIdx + 2 * i];
                        var v = _stack[baseIdx + 2 * i + 1];
                        map[k.ToString()] = (k, v);
                    }
                    _sp = baseIdx;
                    _stack[_sp++] = Value.FromMap(map);
                    break;
                }

                case 0x62: { // opINDEX
                    var key = _stack[--_sp];
                    var cont = _stack[--_sp];
                    if (cont.Kind == ValueKind.Array) {
                        long idx = key.I;
                        if (idx < 0 || idx >= cont.Arr.Count) {
                            string msg = $"[Cryo Security] IndexError: index {idx} out of bounds (len={cont.Arr.Count})";
                            if (!RaiseException(Value.FromStr(msg))) Fatal(msg);
                            break;
                        }
                        _stack[_sp++] = cont.Arr[(int)idx];
                    } else if (cont.Kind == ValueKind.Map) {
                        string k = key.ToString();
                        _stack[_sp++] = cont.Map.TryGetValue(k, out var pair) ? pair.Val : Value.Null;
                    } else if (cont.Kind == ValueKind.Str) {
                        if (!CharAt(cont.S, key.I, out string ch)) {
                            string msg = "[Cryo Security] IndexError: string index out of bounds";
                            if (!RaiseException(Value.FromStr(msg))) Fatal(msg);
                            break;
                        }
                        _stack[_sp++] = Value.FromStr(ch);
                    } else {
                        Fatal("indexing on non-collection");
                    }
                    break;
                }

                case 0x63: { // opSETIDX
                    var val = _stack[--_sp];
                    var key = _stack[--_sp];
                    var cont = _stack[--_sp];
                    if (cont.Kind == ValueKind.Array) {
                        long idx = key.I;
                        if (idx < 0 || idx >= cont.Arr.Count) {
                            string msg = $"[Cryo Security] IndexError: index {idx} out of bounds";
                            if (!RaiseException(Value.FromStr(msg))) Fatal(msg);
                            break;
                        }
                        cont.Arr[(int)idx] = val;
                    } else if (cont.Kind == ValueKind.Map) {
                        cont.Map[key.ToString()] = (key, val);
                    } else {
                        Fatal("index assignment on non-collection");
                    }
                    break;
                }

                case 0x64: { // opLEN
                    var v = _stack[_sp - 1];
                    long len = v.Kind switch {
                        ValueKind.Str => CharLen(v.S),
                        ValueKind.Array => v.Arr.Count,
                        ValueKind.Map => v.Map.Count,
                        _ => 0
                    };
                    _stack[_sp - 1] = Value.FromInt(len);
                    break;
                }

                case 0x65: { // opAPPEND
                    var val = _stack[--_sp];
                    var arr = _stack[--_sp];
                    if (arr.Kind != ValueKind.Array) Fatal("push on a non-array value");
                    arr.Arr.Add(val);
                    _stack[_sp++] = Value.FromInt(arr.Arr.Count);
                    break;
                }

                case 0x66: { // opHAS
                    var key = _stack[--_sp];
                    var mp = _stack[_sp - 1];
                    bool has = (mp.Kind == ValueKind.Map) && mp.Map.ContainsKey(key.ToString());
                    _stack[_sp - 1] = Value.FromBool(has);
                    break;
                }

                case 0x67: { // opKEYS
                    var mp = _stack[_sp - 1];
                    if (mp.Kind != ValueKind.Map) Fatal("keys() applied to a non-map value");
                    var keys = new List<string>(mp.Map.Keys);
                    keys.Sort(StringComparer.Ordinal);
                    var karr = new List<Value>();
                    foreach (var k in keys) karr.Add(mp.Map[k].Key);
                    _stack[_sp - 1] = Value.FromArray(karr);
                    break;
                }

                case 0x70: { // opNATIVE
                    byte nid = code[_pc++];
                    byte argc = code[_pc++];
                    int baseIdx = _sp - argc;
                    var args = new Value[argc];
                    for (int i = 0; i < argc; i++) args[i] = _stack[baseIdx + i];
                    _sp = baseIdx;
                    try {
                        var res = CallNative(nid, args);
                        _stack[_sp++] = res;
                    } catch (CryptoFaultException cfe) {
                        if (!RaiseException(Value.FromStr(cfe.Message))) Fatal(cfe.Message);
                    }
                    break;
                }

                case 0x71: { // opTRYPUSH
                    int rel = ReadI32(code, ref _pc);
                    ushort slot = ReadU16(code, ref _pc);
                    int catchPC = JumpTo(_pc, rel, codelen);
                    if (_hp > HANDLER_MAX - 2) Fatal("malformed .pyro: exception handler stack overflow");
                    _handlers[_hp++] = new Handler { CatchPC = catchPC, SP = _sp, FP = _fp, Slot = (int)slot };
                    break;
                }

                case 0x72: { // opTRYPOP
                    if (_hp > 0) _hp--;
                    break;
                }

                case 0x73: { // opTHROW
                    var v = _stack[--_sp];
                    if (!RaiseException(v)) {
                        Fatal("uncaught exception: " + v.ToString());
                    }
                    break;
                }

                case 0x74: { // opCOALESCE
                    var b = _stack[--_sp];
                    var a = _stack[--_sp];
                    _stack[_sp++] = (a.Kind == ValueKind.Null) ? b : a;
                    break;
                }

                case 0x75: { // opUNWRAP
                    var a = _stack[_sp - 1];
                    if (a.Kind == ValueKind.Null) {
                        _sp--;
                        string um = "[Cryo Security] unwrap of null value";
                        if (!RaiseException(Value.FromStr(um))) Fatal(um);
                    }
                    break;
                }

                case 0x78:
                case 0x79:
                    Fatal("[Cryo Concurrency] spawn/await need the Go VM — this C# VM has no scheduler (roadmap 12.5)");
                    break;

                default:
                    Fatal("invalid opcode in bytecode: 0x" + op.ToString("X2"));
                    break;
            }
        }
    }

    private Value CallNative(byte id, Value[] a) {
        switch (id) {
            case 0: // sqrt
                return Value.FromFloat(Math.Sqrt(a[0].Kind == ValueKind.Float ? a[0].F : a[0].I));
            case 1: { // pow
                double baseVal = a[0].Kind == ValueKind.Float ? a[0].F : a[0].I;
                double expVal = a[1].Kind == ValueKind.Float ? a[1].F : a[1].I;
                return Value.FromFloat(Math.Pow(baseVal, expVal));
            }
            case 2: // abs
                return (a[0].Kind == ValueKind.Float) ? Value.FromFloat(Math.Abs(a[0].F)) : Value.FromInt(Math.Abs(a[0].I));
            case 3: // min
                if (a[0].Kind == ValueKind.Float || a[1].Kind == ValueKind.Float) {
                    double d0 = a[0].Kind == ValueKind.Float ? a[0].F : a[0].I;
                    double d1 = a[1].Kind == ValueKind.Float ? a[1].F : a[1].I;
                    return Value.FromFloat(Math.Min(d0, d1));
                }
                return Value.FromInt(Math.Min(a[0].I, a[1].I));
            case 4: // max
                if (a[0].Kind == ValueKind.Float || a[1].Kind == ValueKind.Float) {
                    double d0 = a[0].Kind == ValueKind.Float ? a[0].F : a[0].I;
                    double d1 = a[1].Kind == ValueKind.Float ? a[1].F : a[1].I;
                    return Value.FromFloat(Math.Max(d0, d1));
                }
                return Value.FromInt(Math.Max(a[0].I, a[1].I));
            case 5: // floor
                return Value.FromFloat(Math.Floor(a[0].Kind == ValueKind.Float ? a[0].F : a[0].I));
            case 6: // ceil
                return Value.FromFloat(Math.Ceiling(a[0].Kind == ValueKind.Float ? a[0].F : a[0].I));
            case 7: { // round
                double d = a[0].Kind == ValueKind.Float ? a[0].F : a[0].I;
                return Value.FromFloat(Math.Round(d, MidpointRounding.AwayFromZero));
            }
            case 8: // to_string
                return Value.FromStr(a[0].ToString());
            case 9: { // to_int
                if (a[0].Kind == ValueKind.Str && long.TryParse(a[0].S, NumberStyles.Integer, CultureInfo.InvariantCulture, out long l))
                    return Value.FromInt(l);
                return (a[0].Kind == ValueKind.Float) ? Value.FromInt((long)a[0].F) : a[0];
            }
            case 10: { // to_number
                if (a[0].Kind == ValueKind.Str && double.TryParse(a[0].S, NumberStyles.Float, CultureInfo.InvariantCulture, out double d))
                    return Value.FromFloat(d);
                return (a[0].Kind == ValueKind.Int) ? Value.FromFloat((double)a[0].I) : a[0];
            }
            case 11: { // remove (map)
                if (a[0].Kind == ValueKind.Map) {
                    a[0].Map.Remove(a[1].ToString());
                }
                return Value.Null;
            }
            case 12: // upper
                return Value.FromStr(a[0].ToString().ToUpperInvariant());
            case 13: // lower
                return Value.FromStr(a[0].ToString().ToLowerInvariant());
            case 14: // trim
                return Value.FromStr(a[0].ToString().Trim());
            case 15: { // contains
                string s = a[0].ToString();
                string sub = a[1].ToString();
                return Value.FromBool(s.Contains(sub));
            }
            case 16: { // find -> character index (#30)
                string s = a[0].ToString();
                string sub = a[1].ToString();
                return Value.FromInt(CharFind(s, sub));
            }
            case 17: { // replace
                string s = a[0].ToString();
                string oldV = a[1].ToString();
                string newV = a[2].ToString();
                if (oldV.Length == 0) {
                    var sb = new StringBuilder();
                    foreach (var r in s.EnumerateRunes()) { sb.Append(newV); sb.Append(r.ToString()); }
                    sb.Append(newV);
                    return Value.FromStr(sb.ToString());
                }
                return Value.FromStr(s.Replace(oldV, newV));
            }
            case 18: { // substr -> Unicode character slice (#30)
                return Value.FromStr(CharSubstr(a[0].ToString(), a[1].I, a[2].I));
            }
            case 19: { // split
                string s = a[0].ToString();
                string sep = a[1].ToString();
                var arr = new List<Value>();
                if (sep.Length == 0) {
                    foreach (var r in s.EnumerateRunes()) arr.Add(Value.FromStr(r.ToString()));
                    return Value.FromArray(arr);
                }
                string[] parts = s.Split(new[] { sep }, StringSplitOptions.None);
                foreach (var p in parts) arr.Add(Value.FromStr(p));
                return Value.FromArray(arr);
            }
            case 20: { // join
                if (a[0].Kind != ValueKind.Array) return Value.FromStr("");
                string sep = a[1].ToString();
                var parts = new List<string>();
                foreach (var x in a[0].Arr) parts.Add(x.ToString());
                return Value.FromStr(string.Join(sep, parts));
            }
            case 21: { // input
                return Value.FromStr(Console.ReadLine() ?? "");
            }
            case 22: { // json_encode
                return Value.FromStr(JsonEncode(a[0]));
            }
            case 26: { // sleep
                long ms = a[0].I;
                if (ms > 0) System.Threading.Thread.Sleep((int)ms);
                return Value.Null;
            }
            case 28: { // read_file
                string path = a[0].ToString();
                if (!File.Exists(path)) return Value.Null;
                return Value.FromStr(File.ReadAllText(path));
            }
            case 29: { // args
                var arr = new List<Value>();
                if (_overrideArgs != null) {
                    foreach (var s in _overrideArgs) arr.Add(Value.FromStr(s));
                    return Value.FromArray(arr);
                }
                string[] cliArgs = Environment.GetCommandLineArgs();
                for (int i = EntryPoint.ArgsStartIdx; i < cliArgs.Length; i++) arr.Add(Value.FromStr(cliArgs[i]));
                return Value.FromArray(arr);
            }
            case 31: { // clamp
                if (a[0].Kind == ValueKind.Float || a[1].Kind == ValueKind.Float || a[2].Kind == ValueKind.Float) {
                    double v = a[0].Kind == ValueKind.Float ? a[0].F : a[0].I;
                    double min = a[1].Kind == ValueKind.Float ? a[1].F : a[1].I;
                    double max = a[2].Kind == ValueKind.Float ? a[2].F : a[2].I;
                    return Value.FromFloat(Math.Clamp(v, min, max));
                }
                return Value.FromInt(Math.Clamp(a[0].I, a[1].I, a[2].I));
            }
            case 32: { // sign
                long v = a[0].I;
                return Value.FromInt(v > 0 ? 1 : (v < 0 ? -1 : 0));
            }
            case 33: { // gcd
                long u = Math.Abs(a[0].I);
                long v = Math.Abs(a[1].I);
                while (v != 0) { long t = v; v = u % v; u = t; }
                return Value.FromInt(u);
            }
            case 34: { // hypot
                double x = a[0].Kind == ValueKind.Float ? a[0].F : a[0].I;
                double y = a[1].Kind == ValueKind.Float ? a[1].F : a[1].I;
                return Value.FromFloat(Math.Sqrt(x * x + y * y));
            }
            case 35: // starts_with
                return Value.FromBool(a[0].ToString().StartsWith(a[1].ToString(), StringComparison.Ordinal));
            case 36: // ends_with
                return Value.FromBool(a[0].ToString().EndsWith(a[1].ToString(), StringComparison.Ordinal));
            case 37: { // repeat
                string s = a[0].ToString();
                int count = (int)a[1].I;
                var sb = new StringBuilder();
                for (int i = 0; i < count; i++) sb.Append(s);
                return Value.FromStr(sb.ToString());
            }
            case 38: { // sort
                if (a[0].Kind == ValueKind.Array) {
                    var copy = new List<Value>(a[0].Arr);
                    copy.Sort((x, y) => {
                        if (x.Kind == ValueKind.Int && y.Kind == ValueKind.Int) return x.I.CompareTo(y.I);
                        if (x.Kind == ValueKind.Float || y.Kind == ValueKind.Float) {
                            double dx = x.Kind == ValueKind.Float ? x.F : x.I;
                            double dy = y.Kind == ValueKind.Float ? y.F : y.I;
                            return dx.CompareTo(dy);
                        }
                        return string.CompareOrdinal(x.ToString(), y.ToString());
                    });
                    return Value.FromArray(copy);
                }
                return a[0];
            }
            case 39: { // reverse
                if (a[0].Kind == ValueKind.Array) {
                    var copy = new List<Value>(a[0].Arr);
                    copy.Reverse();
                    return Value.FromArray(copy);
                }
                return a[0];
            }
            case 40: { // slice
                if (a[0].Kind == ValueKind.Array) {
                    int start = (int)a[1].I;
                    int end = (int)a[2].I;
                    int count = a[0].Arr.Count;
                    if (start < 0) start = 0;
                    if (end > count) end = count;
                    if (start >= end) return Value.FromArray(new List<Value>());
                    return Value.FromArray(a[0].Arr.GetRange(start, end - start));
                }
                if (a[0].Kind == ValueKind.Str) {
                    return Value.FromStr(CharSlice(a[0].S, a[1].I, a[2].I));
                }
                return a[0];
            }
            case 41: { // index_of
                if (a[0].Kind == ValueKind.Array) {
                    for (int i = 0; i < a[0].Arr.Count; i++) {
                        if (a[0].Arr[i].IsEqual(a[1])) return Value.FromInt(i);
                    }
                    return Value.FromInt(-1);
                }
                return Value.FromInt(-1);
            }
            case 42: { // pad_start
                string s = a[0].ToString();
                int width = (int)a[1].I;
                string pad = a[2].ToString();
                return Value.FromStr(NativePad(s, width, pad, true));
            }
            case 43: { // pad_end
                string s = a[0].ToString();
                int width = (int)a[1].I;
                string pad = a[2].ToString();
                return Value.FromStr(NativePad(s, width, pad, false));
            }
            case 44: { // concat
                if (a[0].Kind == ValueKind.Array && a[1].Kind == ValueKind.Array) {
                    var combined = new List<Value>(a[0].Arr);
                    combined.AddRange(a[1].Arr);
                    return Value.FromArray(combined);
                }
                return a[0];
            }
            case 45: { // count
                if (a[0].Kind == ValueKind.Array) {
                    int cnt = 0;
                    foreach (var x in a[0].Arr) if (x.IsEqual(a[1])) cnt++;
                    return Value.FromInt(cnt);
                }
                return Value.FromInt(0);
            }
            case 46: { // sum
                if (a[0].Kind == ValueKind.Array) {
                    bool isFloat = false;
                    double sumF = 0;
                    long sumI = 0;
                    foreach (var x in a[0].Arr) {
                        if (x.Kind == ValueKind.Float) { isFloat = true; sumF += x.F; }
                        else { sumI += x.I; sumF += x.I; }
                    }
                    return isFloat ? Value.FromFloat(sumF) : Value.FromInt(sumI);
                }
                return Value.FromInt(0);
            }
            case 47: // now_ms
                return Value.FromInt(DateTimeOffset.UtcNow.ToUnixTimeMilliseconds());
            case 48: // monotonic_ms
                return Value.FromInt(Environment.TickCount64);
            case 49: // random
                return Value.FromFloat(_rng.NextDouble());
            case 50: { // random_int
                long min = a[0].I;
                long max = a[1].I;
                return Value.FromInt((long)(min + _rng.NextDouble() * (max - min)));
            }
            case 55: // file_exists
                return Value.FromBool(File.Exists(a[0].ToString()));
            case 56: // is_dir
                return Value.FromBool(Directory.Exists(a[0].ToString()));
            case 60: { // file_size
                string path = a[0].ToString();
                return Value.FromInt(File.Exists(path) ? new FileInfo(path).Length : 0);
            }
            case 61: { // write_file
                string path = a[0].ToString();
                string content = a[1].ToString();
                File.WriteAllText(path, content);
                return Value.FromBool(true);
            }
            case 62: { // env
                string varName = a[0].ToString();
                return Value.FromStr(Environment.GetEnvironmentVariable(varName) ?? "");
            }
            case 69: { // sha256
                byte[] hash = System.Security.Cryptography.SHA256.HashData(Encoding.UTF8.GetBytes(a[0].ToString()));
                return Value.FromStr(Convert.ToHexString(hash).ToLowerInvariant());
            }
            case 70: { // hmac_sha256
                using var h = new System.Security.Cryptography.HMACSHA256(Encoding.UTF8.GetBytes(a[0].ToString()));
                byte[] mac = h.ComputeHash(Encoding.UTF8.GetBytes(a[1].ToString()));
                return Value.FromStr(Convert.ToHexString(mac).ToLowerInvariant());
            }
            case 71: { // random_token
                int n = (int)a[0].I;
                if (n <= 0) return Value.FromStr("");
                byte[] buf = System.Security.Cryptography.RandomNumberGenerator.GetBytes(n);
                return Value.FromStr(Convert.ToHexString(buf).ToLowerInvariant());
            }
            case 72: { // append_file
                try {
                    File.AppendAllText(a[0].ToString(), a[1].ToString(), new UTF8Encoding(false));
                    return Value.FromBool(true);
                } catch {
                    return Value.FromBool(false);
                }
            }
            case 73: { // typeof
                return a[0].Kind switch {
                    ValueKind.Null  => Value.FromStr("null"),
                    ValueKind.Bool  => Value.FromStr("bool"),
                    ValueKind.Int   => Value.FromStr("int"),
                    ValueKind.Float => Value.FromStr("number"),
                    ValueKind.Str   => Value.FromStr("string"),
                    ValueKind.Array => Value.FromStr("array"),
                    ValueKind.Map   => Value.FromStr("map"),
                    ValueKind.Func  => Value.FromStr("fn"),
                    _             => Value.FromStr("unknown"),
                };
            }
            case 74: { // byte_len
                return Value.FromInt(Encoding.UTF8.GetByteCount(a[0].ToString()));
            }
            case 75: { // read_bytes
                string path = a[0].ToString();
                var arr = new List<Value>();
                try {
                    byte[] raw = File.ReadAllBytes(path);
                    for (int i = 0; i < raw.Length; i++) arr.Add(Value.FromInt(raw[i]));
                } catch {}
                return Value.FromArray(arr);
            }
            case 76: { // self_exe
                return Value.FromStr(Environment.ProcessPath ?? "");
            }
            case 77: { // run_pyro
                string path = a[0].ToString();
                var cargs = new List<string>();
                if (a.Length > 1 && a[1].Kind == ValueKind.Array) {
                    foreach (var item in a[1].Arr) cargs.Add(item.ToString());
                }
                try {
                    byte[] raw = File.ReadAllBytes(path);
                    var childProg = Load(raw);
                    var childVm = new VM(childProg, cargs.ToArray(), childMode: true);
                    childVm.Run();
                    return Value.FromInt(0);
                } catch (ChildExitException ce) {
                    return Value.FromInt(ce.Code);
                } catch (Exception ex) {
                    Console.Error.WriteLine("[Pyro VM] run_pyro: " + ex.Message);
                    return Value.FromInt(1);
                }
            }
            case 78: { // pyro_run_capture(path, args, force_sandbox) -> map
                var sw = System.Diagnostics.Stopwatch.StartNew();
                string path = a[0].ToString();
                var cargs = new List<string>();
                if (a.Length > 1 && a[1].Kind == ValueKind.Array) {
                    foreach (var item in a[1].Arr) cargs.Add(item.ToString());
                }
                bool forceSb = a.Length > 2 && a[2].IsTruthy();
                var outW = new StringWriter();
                var errB = new StringBuilder();
                bool ok = true;
                long ec = 0;
                try {
                    byte[] raw = File.ReadAllBytes(path);
                    var childProg = Load(raw);
                    if (_prog.Sandboxed || forceSb) childProg.Sandboxed = true;
                    var childVm = new VM(childProg, cargs.ToArray(), childMode: true, outWriter: outW, errCapture: errB);
                    childVm.Run();
                } catch (ChildExitException ce) {
                    ok = false; ec = ce.Code;
                } catch (Exception ex) {
                    ok = false; ec = 1;
                    if (errB.Length == 0) errB.Append(ex.Message);
                }
                sw.Stop();
                var m = new Dictionary<string, (Value Key, Value Val)> {
                    ["ok"] = (Value.FromStr("ok"), Value.FromBool(ok)),
                    ["exit_code"] = (Value.FromStr("exit_code"), Value.FromInt(ec)),
                    ["stdout"] = (Value.FromStr("stdout"), Value.FromStr(outW.ToString().Replace("\r\n", "\n"))),
                    ["error"] = (Value.FromStr("error"), Value.FromStr(errB.ToString())),
                    ["duration_ms"] = (Value.FromStr("duration_ms"), Value.FromInt(sw.ElapsedMilliseconds)),
                };
                return Value.FromMap(m);
            }
            case 79: { // pyro_call(path, fn_name, fn_args, force_sandbox) -> map
                var sw = System.Diagnostics.Stopwatch.StartNew();
                string path = a[0].ToString();
                string fnName = a[1].ToString();
                var fnArgs = (a.Length > 2 && a[2].Kind == ValueKind.Array) ? a[2].Arr : new List<Value>();
                bool forceSb = a.Length > 3 && a[3].IsTruthy();
                var outW = new StringWriter();
                var errB = new StringBuilder();
                bool ok = true;
                long ec = 0;
                Value res = Value.Null;
                try {
                    byte[] raw = File.ReadAllBytes(path);
                    var childProg = Load(raw);
                    if (_prog.Sandboxed || forceSb) childProg.Sandboxed = true;
                    int fnIdx = -1;
                    for (int i = 0; i < childProg.Funcs.Count; i++) {
                        if (childProg.Funcs[i].Name == fnName) { fnIdx = i; break; }
                    }
                    if (fnIdx < 0) {
                        ok = false; ec = 1;
                        errB.Append($"function '{fnName}' not found in {path}");
                    } else if (fnArgs.Count != childProg.Funcs[fnIdx].NParams) {
                        ok = false; ec = 1;
                        errB.Append($"function '{fnName}' expects {childProg.Funcs[fnIdx].NParams} argument(s), got {fnArgs.Count}");
                    } else {
                        var childVm = new VM(childProg, Array.Empty<string>(), childMode: true, outWriter: outW, errCapture: errB);
                        res = childVm.RunEntry(fnIdx, fnArgs);
                    }
                } catch (ChildExitException ce) {
                    ok = false; ec = ce.Code;
                } catch (Exception ex) {
                    ok = false; ec = 1;
                    if (errB.Length == 0) errB.Append(ex.Message);
                }
                sw.Stop();
                var m = new Dictionary<string, (Value Key, Value Val)> {
                    ["ok"] = (Value.FromStr("ok"), Value.FromBool(ok)),
                    ["exit_code"] = (Value.FromStr("exit_code"), Value.FromInt(ec)),
                    ["result"] = (Value.FromStr("result"), res),
                    ["stdout"] = (Value.FromStr("stdout"), Value.FromStr(outW.ToString().Replace("\r\n", "\n"))),
                    ["error"] = (Value.FromStr("error"), Value.FromStr(errB.ToString())),
                    ["duration_ms"] = (Value.FromStr("duration_ms"), Value.FromInt(sw.ElapsedMilliseconds)),
                };
                return Value.FromMap(m);
            }
            case 80: { // polyglot_exec(lang, code, input_json) -> map
                var sw = System.Diagnostics.Stopwatch.StartNew();
                string lang = a[0].ToString().Trim().ToLowerInvariant();
                string codeStr = a[1].ToString();
                string inputJson = a[2].ToString();
                bool isWin = OperatingSystem.IsWindows();
                string ext = lang switch {
                    "python" or "py" => ".py",
                    "node" or "js" or "javascript" => ".js",
                    "go" => ".go",
                    "shell" or "sh" or "powershell" or "bash" => isWin ? ".ps1" : ".sh",
                    _ => ""
                };
                if (string.IsNullOrEmpty(ext)) {
                    sw.Stop();
                    return Value.FromMap(new Dictionary<string, (Value Key, Value Val)> {
                        ["ok"] = (Value.FromStr("ok"), Value.FromBool(false)),
                        ["exit_code"] = (Value.FromStr("exit_code"), Value.FromInt(1)),
                        ["stdout"] = (Value.FromStr("stdout"), Value.FromStr("")),
                        ["stderr"] = (Value.FromStr("stderr"), Value.FromStr("unsupported polyglot language: " + a[0].ToString())),
                        ["duration_ms"] = (Value.FromStr("duration_ms"), Value.FromInt(sw.ElapsedMilliseconds)),
                    });
                }
                string tmp = Path.Combine(Path.GetTempPath(), "cryo_pg_" + Guid.NewGuid().ToString("N") + ext);
                File.WriteAllText(tmp, codeStr, new UTF8Encoding(false));
                try {
                    var psi = new System.Diagnostics.ProcessStartInfo {
                        RedirectStandardInput = true,
                        RedirectStandardOutput = true,
                        RedirectStandardError = true,
                        UseShellExecute = false,
                        CreateNoWindow = true,
                    };
                    psi.Environment["CRYO_INPUT"] = inputJson;
                    psi.Environment["PYTHONIOENCODING"] = "utf-8";
                    if (ext == ".py") { psi.FileName = isWin ? "python" : "python3"; psi.ArgumentList.Add(tmp); }
                    else if (ext == ".js") { psi.FileName = "node"; psi.ArgumentList.Add(tmp); }
                    else if (ext == ".go") { psi.FileName = "go"; psi.ArgumentList.Add("run"); psi.ArgumentList.Add(tmp); }
                    else if (isWin) {
                        psi.FileName = "powershell";
                        psi.ArgumentList.Add("-NoProfile"); psi.ArgumentList.Add("-NonInteractive");
                        psi.ArgumentList.Add("-ExecutionPolicy"); psi.ArgumentList.Add("Bypass");
                        psi.ArgumentList.Add("-File"); psi.ArgumentList.Add(tmp);
                    } else { psi.FileName = "sh"; psi.ArgumentList.Add(tmp); }
                    using var proc = System.Diagnostics.Process.Start(psi);
                    proc.StandardInput.Write(inputJson);
                    proc.StandardInput.Close();
                    string sout = proc.StandardOutput.ReadToEnd();
                    string serr = proc.StandardError.ReadToEnd();
                    proc.WaitForExit();
                    sw.Stop();
                    return Value.FromMap(new Dictionary<string, (Value Key, Value Val)> {
                        ["ok"] = (Value.FromStr("ok"), Value.FromBool(proc.ExitCode == 0)),
                        ["exit_code"] = (Value.FromStr("exit_code"), Value.FromInt(proc.ExitCode)),
                        ["stdout"] = (Value.FromStr("stdout"), Value.FromStr(sout)),
                        ["stderr"] = (Value.FromStr("stderr"), Value.FromStr(serr)),
                        ["duration_ms"] = (Value.FromStr("duration_ms"), Value.FromInt(sw.ElapsedMilliseconds)),
                    });
                } catch (Exception ex) {
                    sw.Stop();
                    return Value.FromMap(new Dictionary<string, (Value Key, Value Val)> {
                        ["ok"] = (Value.FromStr("ok"), Value.FromBool(false)),
                        ["exit_code"] = (Value.FromStr("exit_code"), Value.FromInt(1)),
                        ["stdout"] = (Value.FromStr("stdout"), Value.FromStr("")),
                        ["stderr"] = (Value.FromStr("stderr"), Value.FromStr(ex.Message)),
                        ["duration_ms"] = (Value.FromStr("duration_ms"), Value.FromInt(sw.ElapsedMilliseconds)),
                    });
                } finally {
                    try { File.Delete(tmp); } catch {}
                }
            }
            case 81: // cpu_count
                return Value.FromInt(Environment.ProcessorCount);
            case 82: { // thread_spawn(fn) -> int
                var fnVal = a[0];
                if (fnVal.Kind != ValueKind.Func) Fatal("thread_spawn() requires a function or closure");
                int fi = fnVal.FnIdx;
                var initArgs = new List<Value>();
                if (fnVal.Captures != null) {
                    foreach (var c in fnVal.Captures) initArgs.Add(CloneValue(c));
                }
                var initGlobals = new List<Value>(_globals.Count);
                foreach (var g in _globals) initGlobals.Add(CloneValue(g));
                long hid = Interlocked.Increment(ref _nextSyncId);
                var progRef = _prog;
                var outRef = _outWriter;
                var task = Task.Run(() => {
                    var errB = new StringBuilder();
                    try {
                        var wvm = new VM(progRef, _overrideArgs, childMode: true, outWriter: outRef, errCapture: errB, initGlobals: initGlobals);
                        var res = wvm.RunEntry(fi, initArgs);
                        return (CloneValue(res), (string)null);
                    } catch (ChildExitException) {
                        return (Value.Null, errB.Length > 0 ? errB.ToString() : "thread failed");
                    } catch (Exception ex) {
                        return (Value.Null, ex.Message);
                    }
                });
                _threads[hid] = task;
                return Value.FromInt(hid);
            }
            case 83: { // thread_join(id) -> any
                long hid = a[0].I;
                if (!_threads.TryGetValue(hid, out var task)) {
                    string msg = $"[Cryo Concurrency] invalid thread handle {hid}";
                    if (!RaiseException(Value.FromStr(msg))) Fatal(msg);
                    return Value.Null;
                }
                var (res, err) = task.GetAwaiter().GetResult();
                if (!string.IsNullOrEmpty(err)) {
                    if (!RaiseException(Value.FromStr(err))) Fatal(err);
                    return Value.Null;
                }
                return CloneValue(res);
            }
            case 84: { // chan_new(cap) -> int
                int cap = (int)a[0].I;
                long hid = Interlocked.Increment(ref _nextSyncId);
                _chans[hid] = cap > 0
                    ? new BlockingCollection<Value>(new ConcurrentQueue<Value>(), cap)
                    : new BlockingCollection<Value>(new ConcurrentQueue<Value>());
                return Value.FromInt(hid);
            }
            case 85: { // chan_send(ch, val) -> bool
                if (!_chans.TryGetValue(a[0].I, out var ch)) return Value.FromBool(false);
                try {
                    ch.Add(CloneValue(a[1]));
                    return Value.FromBool(true);
                } catch {
                    return Value.FromBool(false);
                }
            }
            case 86: { // chan_recv(ch) -> any
                if (!_chans.TryGetValue(a[0].I, out var ch)) return Value.Null;
                try {
                    return CloneValue(ch.Take());
                } catch {
                    return Value.Null;
                }
            }
            case 87: { // chan_try_recv(ch) -> map
                if (!_chans.TryGetValue(a[0].I, out var ch)) {
                    return Value.FromMap(new Dictionary<string, (Value Key, Value Val)> {
                        ["ok"] = (Value.FromStr("ok"), Value.FromBool(false)),
                        ["value"] = (Value.FromStr("value"), Value.Null),
                        ["closed"] = (Value.FromStr("closed"), Value.FromBool(true)),
                    });
                }
                if (ch.TryTake(out var v)) {
                    return Value.FromMap(new Dictionary<string, (Value Key, Value Val)> {
                        ["ok"] = (Value.FromStr("ok"), Value.FromBool(true)),
                        ["value"] = (Value.FromStr("value"), CloneValue(v)),
                        ["closed"] = (Value.FromStr("closed"), Value.FromBool(false)),
                    });
                }
                return Value.FromMap(new Dictionary<string, (Value Key, Value Val)> {
                    ["ok"] = (Value.FromStr("ok"), Value.FromBool(false)),
                    ["value"] = (Value.FromStr("value"), Value.Null),
                    ["closed"] = (Value.FromStr("closed"), Value.FromBool(ch.IsCompleted)),
                });
            }
            case 88: { // chan_close(ch)
                if (_chans.TryGetValue(a[0].I, out var ch)) {
                    try { ch.CompleteAdding(); } catch {}
                }
                return Value.Null;
            }
            case 89: { // mutex_new
                long hid = Interlocked.Increment(ref _nextSyncId);
                _mutexes[hid] = new object();
                return Value.FromInt(hid);
            }
            case 90: { // mutex_lock
                if (_mutexes.TryGetValue(a[0].I, out var lk)) Monitor.Enter(lk);
                return Value.Null;
            }
            case 91: { // mutex_unlock
                if (_mutexes.TryGetValue(a[0].I, out var lk)) Monitor.Exit(lk);
                return Value.Null;
            }
            case 92: { // atomic_new
                long hid = Interlocked.Increment(ref _nextSyncId);
                _atomics[hid] = new long[] { a[0].I };
                return Value.FromInt(hid);
            }
            case 93: { // atomic_load
                return _atomics.TryGetValue(a[0].I, out var box) ? Value.FromInt(Volatile.Read(ref box[0])) : Value.FromInt(0);
            }
            case 94: { // atomic_store
                if (_atomics.TryGetValue(a[0].I, out var box)) Volatile.Write(ref box[0], a[1].I);
                return Value.Null;
            }
            case 95: { // atomic_add
                return _atomics.TryGetValue(a[0].I, out var box) ? Value.FromInt(Interlocked.Add(ref box[0], a[1].I)) : Value.FromInt(0);
            }
            case 96: { // atomic_cas
                if (!_atomics.TryGetValue(a[0].I, out var box)) return Value.FromBool(false);
                long orig = Interlocked.CompareExchange(ref box[0], a[2].I, a[1].I);
                return Value.FromBool(orig == a[1].I);
            }
            case 97: return Value.FromFloat(Math.Sin(AsDbl(a[0])));
            case 98: return Value.FromFloat(Math.Cos(AsDbl(a[0])));
            case 99: return Value.FromFloat(Math.Tan(AsDbl(a[0])));
            case 100: return Value.FromFloat(Math.Atan2(AsDbl(a[0]), AsDbl(a[1])));
            case 101: return Value.FromFloat(Math.Exp(AsDbl(a[0])));
            case 102: return Value.FromFloat(Math.Log(AsDbl(a[0])));
            case 103: return Value.FromInt((long)(_monoSw.ElapsedTicks * 1_000_000L / System.Diagnostics.Stopwatch.Frequency));
            case 104: { // fbuf_new
                long n = a[0].I < 0 ? 0 : a[0].I;
                if (n > 16777216) Fatal($"[Cryo Security] ResourceLimit: fbuf_new({n}) exceeds max elements (16777216)");
                long hid = Interlocked.Increment(ref _nextSyncId);
                _fbufs[hid] = new double[n];
                return Value.FromInt(hid);
            }
            case 105: { // fbuf_get
                if (_fbufs.TryGetValue(a[0].I, out var fbg) && a[1].I >= 0 && a[1].I < fbg.Length)
                    return Value.FromFloat(fbg[a[1].I]);
                return Value.FromFloat(0.0);
            }
            case 106: { // fbuf_set
                if (_fbufs.TryGetValue(a[0].I, out var fbs) && a[1].I >= 0 && a[1].I < fbs.Length)
                    fbs[a[1].I] = AsDbl(a[2]);
                return Value.Null;
            }
            case 107: return Value.FromInt(_fbufs.TryGetValue(a[0].I, out var fbl) ? fbl.Length : 0);
            case 108: { _fbufs.TryRemove(a[0].I, out _); return Value.Null; }
            case 109: { // surf_new
                long sw = a[0].I < 1 ? 1 : a[0].I, sh = a[1].I < 1 ? 1 : a[1].I;
                if (sw > 8192 || sh > 8192 || sw * sh > 16777216)
                    Fatal($"[Cryo Security] ResourceLimit: surf_new({sw}, {sh}) exceeds safe limit (8192x8192 / 16777216 px)");
                long hid = Interlocked.Increment(ref _nextSyncId);
                _surfs[hid] = new VmSurface((int)sw, (int)sh);
                return Value.FromInt(hid);
            }
            case 110: { // surf_clear
                if (_surfs.TryGetValue(a[0].I, out var s)) {
                    Array.Fill(s.Pix, unchecked((uint)a[1].I));
                    Array.Fill(s.ZBuf, float.PositiveInfinity);
                }
                return Value.Null;
            }
            case 111: { // surf_set
                if (_surfs.TryGetValue(a[0].I, out var s)) {
                    int x = (int)a[1].I, y = (int)a[2].I;
                    if (x >= 0 && y >= 0 && x < s.W && y < s.H) {
                        int idx = y * s.W + x;
                        s.Pix[idx] = BlendARGB(s.Pix[idx], unchecked((uint)a[3].I));
                    }
                }
                return Value.Null;
            }
            case 112: { // surf_get
                if (_surfs.TryGetValue(a[0].I, out var s)) {
                    int x = (int)a[1].I, y = (int)a[2].I;
                    if (x >= 0 && y >= 0 && x < s.W && y < s.H) return Value.FromInt(s.Pix[y * s.W + x]);
                }
                return Value.FromInt(0);
            }
            case 113: { // surf_rect
                if (_surfs.TryGetValue(a[0].I, out var s)) {
                    int x0 = Math.Max(0, (int)a[1].I), y0 = Math.Max(0, (int)a[2].I);
                    int x1 = Math.Min(s.W, (int)(a[1].I + a[3].I)), y1 = Math.Min(s.H, (int)(a[2].I + a[4].I));
                    uint col = unchecked((uint)a[5].I);
                    uint sa = (col >> 24) & 0xFF;
                    if (sa > 0 && x0 < x1 && y0 < y1) {
                        for (int py = y0; py < y1; py++) {
                            int b = py * s.W;
                            if (sa == 255) { for (int px = x0; px < x1; px++) s.Pix[b + px] = col; }
                            else { for (int px = x0; px < x1; px++) s.Pix[b + px] = BlendARGB(s.Pix[b + px], col); }
                        }
                    }
                }
                return Value.Null;
            }
            case 114: { // surf_line
                if (_surfs.TryGetValue(a[0].I, out var s)) {
                    long x0 = a[1].I, y0 = a[2].I, x1 = a[3].I, y1 = a[4].I;
                    uint col = unchecked((uint)a[5].I);
                    long dx = Math.Abs(x1 - x0), dy = Math.Abs(y1 - y0);
                    long sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, err = dx - dy;
                    long x = x0, y = y0;
                    while (true) {
                        if (x >= 0 && y >= 0 && x < s.W && y < s.H) {
                            int idx = (int)(y * s.W + x);
                            s.Pix[idx] = BlendARGB(s.Pix[idx], col);
                        }
                        if (x == x1 && y == y1) break;
                        long e2 = err * 2;
                        if (e2 > -dy) { err -= dy; x += sx; }
                        if (e2 < dx) { err += dx; y += sy; }
                    }
                }
                return Value.Null;
            }
            case 115: { // surf_circle
                if (_surfs.TryGetValue(a[0].I, out var s)) {
                    long cx = a[1].I, cy = a[2].I, r = a[3].I;
                    uint col = unchecked((uint)a[4].I);
                    if (r >= 0 && ((col >> 24) & 0xFF) > 0) {
                        int y0 = Math.Max(0, (int)(cy - r)), y1 = Math.Min(s.H - 1, (int)(cy + r));
                        long r2 = r * r;
                        for (int py = y0; py <= y1; py++) {
                            long dy = py - cy, rem = r2 - dy * dy;
                            if (rem < 0) continue;
                            int span = (int)Math.Sqrt(rem);
                            int x0 = Math.Max(0, (int)cx - span), x1 = Math.Min(s.W - 1, (int)cx + span);
                            int b = py * s.W;
                            for (int px = x0; px <= x1; px++) s.Pix[b + px] = BlendARGB(s.Pix[b + px], col);
                        }
                    }
                }
                return Value.Null;
            }
            case 116: { // surf_tri
                if (_surfs.TryGetValue(a[0].I, out var s) && a[1].Kind == ValueKind.Array && a[1].Arr != null && a[1].Arr.Count >= 6) {
                    var arr = a[1].Arr;
                    uint col = unchecked((uint)a[2].I);
                    if (((col >> 24) & 0xFF) == 0) return Value.Null;
                    bool useZ = arr.Count >= 9;
                    double x0 = AsDbl(arr[0]), y0 = AsDbl(arr[1]), z0 = useZ ? AsDbl(arr[2]) : 0;
                    double x1 = useZ ? AsDbl(arr[3]) : AsDbl(arr[2]), y1 = useZ ? AsDbl(arr[4]) : AsDbl(arr[3]), z1 = useZ ? AsDbl(arr[5]) : 0;
                    double x2 = useZ ? AsDbl(arr[6]) : AsDbl(arr[4]), y2 = useZ ? AsDbl(arr[7]) : AsDbl(arr[5]), z2 = useZ ? AsDbl(arr[8]) : 0;
                    double area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
                    if (area == 0) return Value.Null;
                    if (area < 0) { (x1, x2) = (x2, x1); (y1, y2) = (y2, y1); (z1, z2) = (z2, z1); area = -area; }
                    double invA = 1.0 / area;
                    int minX = Math.Max(0, (int)Math.Floor(Math.Min(x0, Math.Min(x1, x2))));
                    int maxX = Math.Min(s.W - 1, (int)Math.Ceiling(Math.Max(x0, Math.Max(x1, x2))));
                    int minY = Math.Max(0, (int)Math.Floor(Math.Min(y0, Math.Min(y1, y2))));
                    int maxY = Math.Min(s.H - 1, (int)Math.Ceiling(Math.Max(y0, Math.Max(y1, y2))));
                    for (int py = minY; py <= maxY; py++) {
                        double fy = py + 0.5;
                        int b = py * s.W;
                        for (int px = minX; px <= maxX; px++) {
                            double fx = px + 0.5;
                            double w0 = (x2 - x1) * (fy - y1) - (y2 - y1) * (fx - x1);
                            double w1 = (x0 - x2) * (fy - y2) - (y0 - y2) * (fx - x2);
                            double w2 = (x1 - x0) * (fy - y0) - (y1 - y0) * (fx - x0);
                            if (w0 >= 0 && w1 >= 0 && w2 >= 0) {
                                int idx = b + px;
                                if (useZ) {
                                    float z = (float)((w0 * z0 + w1 * z1 + w2 * z2) * invA);
                                    if (z >= s.ZBuf[idx]) continue;
                                    s.ZBuf[idx] = z;
                                }
                                s.Pix[idx] = BlendARGB(s.Pix[idx], col);
                            }
                        }
                    }
                }
                return Value.Null;
            }
            case 117: { // surf_blit
                if (_surfs.TryGetValue(a[0].I, out var dst) && _surfs.TryGetValue(a[1].I, out var src)) {
                    int dx0 = (int)a[2].I, dy0 = (int)a[3].I, sx0 = 0, sy0 = 0, cw = src.W, ch = src.H;
                    if (dx0 < 0) { sx0 = -dx0; cw += dx0; dx0 = 0; }
                    if (dy0 < 0) { sy0 = -dy0; ch += dy0; dy0 = 0; }
                    if (dx0 + cw > dst.W) cw = dst.W - dx0;
                    if (dy0 + ch > dst.H) ch = dst.H - dy0;
                    for (int row = 0; row < ch; row++) {
                        int sb = (sy0 + row) * src.W + sx0, db = (dy0 + row) * dst.W + dx0;
                        for (int col = 0; col < cw; col++) {
                            uint c = src.Pix[sb + col];
                            if ((c >> 24) == 0) continue;
                            dst.Pix[db + col] = BlendARGB(dst.Pix[db + col], c);
                        }
                    }
                }
                return Value.Null;
            }
            case 118: { // surf_save_bmp
                if (_prog.Sandboxed) Fatal("[Cryo Security] Sandbox: surf_save_bmp() blocked");
                if (!_surfs.TryGetValue(a[0].I, out var s)) return Value.FromBool(false);
                int w = s.W, h = s.H, stride = (w * 3 + 3) & ~3, imgSz = stride * h, fSz = 54 + imgSz;
                var buf = new byte[fSz];
                buf[0] = (byte)'B'; buf[1] = (byte)'M';
                BitConverter.TryWriteBytes(buf.AsSpan(2, 4), (uint)fSz);
                BitConverter.TryWriteBytes(buf.AsSpan(10, 4), 54u);
                BitConverter.TryWriteBytes(buf.AsSpan(14, 4), 40u);
                BitConverter.TryWriteBytes(buf.AsSpan(18, 4), (uint)w);
                BitConverter.TryWriteBytes(buf.AsSpan(22, 4), (uint)h);
                BitConverter.TryWriteBytes(buf.AsSpan(26, 2), (ushort)1);
                BitConverter.TryWriteBytes(buf.AsSpan(28, 2), (ushort)24);
                BitConverter.TryWriteBytes(buf.AsSpan(34, 4), (uint)imgSz);
                for (int y = 0; y < h; y++) {
                    int sr = (h - 1 - y) * w, dof = 54 + y * stride;
                    for (int x = 0; x < w; x++) {
                        uint c = s.Pix[sr + x];
                        buf[dof + x * 3 + 0] = (byte)(c & 0xFF);
                        buf[dof + x * 3 + 1] = (byte)((c >> 8) & 0xFF);
                        buf[dof + x * 3 + 2] = (byte)((c >> 16) & 0xFF);
                    }
                }
                try { File.WriteAllBytes(a[1].ToString(), buf); return Value.FromBool(true); }
                catch { return Value.FromBool(false); }
            }
            case 119: { _surfs.TryRemove(a[0].I, out _); return Value.Null; }
            case 120: { // sha512(s)
                byte[] h = SHA512.HashData(Encoding.UTF8.GetBytes(a[0].ToString()));
                return Value.FromStr(Convert.ToHexString(h).ToLowerInvariant());
            }
            case 121: { // pbkdf2_sha256(password, salt, iterations, dk_len)
                int iters = (int)a[2].I;
                int dkLen = (int)a[3].I;
                if (iters < 1 || iters > 1000000 || dkLen < 1 || dkLen > 64)
                    throw new CryptoFaultException("[Cryo Crypto] pbkdf2_sha256: invalid parameters (iterations 1..1000000, dk_len 1..64)");
                byte[] dk = Rfc2898DeriveBytes.Pbkdf2(
                    Encoding.UTF8.GetBytes(a[0].ToString()),
                    Encoding.UTF8.GetBytes(a[1].ToString()),
                    iters, HashAlgorithmName.SHA256, dkLen);
                return Value.FromStr(Convert.ToHexString(dk).ToLowerInvariant());
            }
            case 122: { // aes_gcm_encrypt(key_hex, plaintext, aad)
                byte[] key;
                try { key = Convert.FromHexString(a[0].ToString().Trim()); }
                catch { throw new CryptoFaultException("[Cryo Crypto] aes_gcm: key must be 64 hex chars (32 bytes)"); }
                if (key.Length != 32) throw new CryptoFaultException("[Cryo Crypto] aes_gcm: key must be 64 hex chars (32 bytes)");
                byte[] pt = Encoding.UTF8.GetBytes(a[1].ToString());
                if (pt.Length > 33554432) throw new CryptoFaultException("[Cryo Security] ResourceLimit: aes_gcm_encrypt exceeds max plaintext (32MB)");
                byte[] aad = Encoding.UTF8.GetBytes(a[2].ToString());
                byte[] nonce = RandomNumberGenerator.GetBytes(12);
                byte[] ct = new byte[pt.Length];
                byte[] tag = new byte[16];
                using (var gcm = new AesGcm(key, 16)) { gcm.Encrypt(nonce, pt, ct, tag, aad); }
                return Value.FromStr("v1:" + Convert.ToHexString(nonce).ToLowerInvariant() + ":" +
                    Convert.ToHexString(ct).ToLowerInvariant() + ":" + Convert.ToHexString(tag).ToLowerInvariant());
            }
            case 123: { // aes_gcm_decrypt(key_hex, ciphertext, aad)
                byte[] key;
                try { key = Convert.FromHexString(a[0].ToString().Trim()); }
                catch { throw new CryptoFaultException("[Cryo Crypto] aes_gcm: key must be 64 hex chars (32 bytes)"); }
                if (key.Length != 32) throw new CryptoFaultException("[Cryo Crypto] aes_gcm: key must be 64 hex chars (32 bytes)");
                string[] parts = a[1].ToString().Trim().Split(':');
                if (parts.Length != 4 || parts[0] != "v1")
                    throw new CryptoFaultException("[Cryo Crypto] aes_gcm_decrypt: authentication failed");
                try {
                    byte[] nonce = Convert.FromHexString(parts[1]);
                    byte[] ct = Convert.FromHexString(parts[2]);
                    byte[] tag = Convert.FromHexString(parts[3]);
                    if (nonce.Length != 12 || tag.Length != 16)
                        throw new CryptoFaultException("[Cryo Crypto] aes_gcm_decrypt: authentication failed");
                    byte[] pt = new byte[ct.Length];
                    byte[] aad = Encoding.UTF8.GetBytes(a[2].ToString());
                    using (var gcm = new AesGcm(key, 16)) { gcm.Decrypt(nonce, ct, tag, pt, aad); }
                    return Value.FromStr(Encoding.UTF8.GetString(pt));
                } catch (CryptoFaultException) { throw; }
                catch { throw new CryptoFaultException("[Cryo Crypto] aes_gcm_decrypt: authentication failed"); }
            }
            case 124: { // base64url_encode(s)
                string b64 = Convert.ToBase64String(Encoding.UTF8.GetBytes(a[0].ToString()));
                return Value.FromStr(b64.Replace('+', '-').Replace('/', '_').TrimEnd('='));
            }
            case 125: { // base64url_decode(s)
                try {
                    string s = a[0].ToString().Trim().Replace('-', '+').Replace('_', '/');
                    int mod = s.Length % 4;
                    if (mod == 2) s += "==";
                    else if (mod == 3) s += "=";
                    else if (mod == 1) throw new FormatException();
                    return Value.FromStr(Encoding.UTF8.GetString(Convert.FromBase64String(s)));
                } catch {
                    throw new CryptoFaultException("[Cryo Crypto] base64url_decode: invalid base64url");
                }
            }
            default:
                return Value.Null;
        }
    }

    private sealed class CryptoFaultException : Exception {
        public CryptoFaultException(string msg) : base(msg) {}
    }

    private static bool HasSurrogate(string s) {
        for (int i = 0; i < s.Length; i++) if (char.IsSurrogate(s[i])) return true;
        return false;
    }

    private static long CharLen(string s) {
        if (!HasSurrogate(s)) return s.Length;
        long n = 0;
        for (int i = 0; i < s.Length; i++) {
            if (char.IsHighSurrogate(s[i]) && i + 1 < s.Length && char.IsLowSurrogate(s[i + 1])) i++;
            n++;
        }
        return n;
    }

    private static bool CharAt(string s, long idx, out string ch) {
        if (idx < 0) { ch = ""; return false; }
        if (!HasSurrogate(s)) {
            if (idx >= s.Length) { ch = ""; return false; }
            ch = s[(int)idx].ToString();
            return true;
        }
        long ci = 0;
        for (int i = 0; i < s.Length; i++) {
            int step = (char.IsHighSurrogate(s[i]) && i + 1 < s.Length && char.IsLowSurrogate(s[i + 1])) ? 2 : 1;
            if (ci == idx) { ch = s.Substring(i, step); return true; }
            i += step - 1;
            ci++;
        }
        ch = "";
        return false;
    }

    private static string CharSubstr(string s, long start, long n) {
        if (start < 0) start = 0;
        if (n == 0) return "";
        if (!HasSurrogate(s)) {
            if (start >= s.Length) return "";
            if (n < 0) return s.Substring((int)start);
            int take = (n < s.Length - start) ? (int)n : (s.Length - (int)start);
            return s.Substring((int)start, take);
        }
        int bs = s.Length, be = s.Length;
        long ci = 0, taken = 0;
        bool started = false;
        for (int i = 0; i < s.Length; ) {
            if (!started && ci == start) { bs = i; started = true; if (n < 0) { be = s.Length; break; } }
            if (started && n > 0) {
                if (taken == n) { be = i; break; }
                taken++;
            }
            int step = (char.IsHighSurrogate(s[i]) && i + 1 < s.Length && char.IsLowSurrogate(s[i + 1])) ? 2 : 1;
            i += step;
            ci++;
        }
        if (!started || bs >= be) return "";
        return s.Substring(bs, be - bs);
    }

    private static string CharSlice(string s, long start, long end) {
        if (start < 0) start = 0;
        if (end <= start) return "";
        return CharSubstr(s, start, end - start);
    }

    private static long CharFind(string s, string sub) {
        int idx = s.IndexOf(sub, StringComparison.Ordinal);
        if (idx < 0) return -1;
        if (!HasSurrogate(s)) return idx;
        return CharLen(s.Substring(0, idx));
    }

    private static string NativePad(string s, int width, string pad, bool atStart) {
        long cur = CharLen(s);
        long padLen = CharLen(pad);
        if (cur >= width || padLen == 0) return s;
        long need = width - cur;
        var sb = new StringBuilder();
        long written = 0;
        while (written + padLen <= need) { sb.Append(pad); written += padLen; }
        if (written < need) sb.Append(CharSubstr(pad, 0, need - written));
        string filler = sb.ToString();
        return atStart ? (filler + s) : (s + filler);
    }

    private static string JsonQuote(string s) {
        if (s == null) return "null";
        var sb = new StringBuilder("\"");
        foreach (char c in s) {
            if (c == '"') sb.Append("\\\"");
            else if (c == '\\') sb.Append("\\\\");
            else if (c == '\b') sb.Append("\\b");
            else if (c == '\f') sb.Append("\\f");
            else if (c == '\n') sb.Append("\\n");
            else if (c == '\r') sb.Append("\\r");
            else if (c == '\t') sb.Append("\\t");
            else sb.Append(c);
        }
        sb.Append("\"");
        return sb.ToString();
    }

    private static string JsonEncode(Value v) {
        if (v == null || v.Kind == ValueKind.Null) return "null";
        if (v.Kind == ValueKind.Bool) return v.B ? "true" : "false";
        if (v.Kind == ValueKind.Int) return v.I.ToString(CultureInfo.InvariantCulture);
        if (v.Kind == ValueKind.Float) return Value.FormatFloat(v.F);
        if (v.Kind == ValueKind.Str) return JsonQuote(v.S);
        if (v.Kind == ValueKind.Array) {
            var parts = new List<string>();
            foreach (var x in v.Arr) parts.Add(JsonEncode(x));
            return "[" + string.Join(",", parts) + "]";
        }
        if (v.Kind == ValueKind.Map) {
            var keys = new List<string>(v.Map.Keys);
            keys.Sort(StringComparer.Ordinal);
            var parts = new List<string>();
            foreach (var k in keys) {
                parts.Add(JsonQuote(v.Map[k].Key.ToString()) + ":" + JsonEncode(v.Map[k].Val));
            }
            return "{" + string.Join(",", parts) + "}";
        }
        return JsonQuote(v.ToString());
    }

    // Checked before allocating: a corrupt length would reserve gigabytes.
    private static void NeedBytes(byte[] data, int pos, uint want, string what) {
        if (want <= data.Length - pos) return;
        Console.Error.WriteLine($"[Pyro VM] malformed .pyro: {what} needs {want} byte(s) at offset {pos}, but the file has only {data.Length - pos} left");
        Environment.Exit(1);
    }

    public static Program Load(byte[] data) {
        if (data == null || data.Length < 6 ||
            data[0] != 'P' || data[1] != 'Y' || data[2] != 'R' || data[3] != 'O') {
            Console.Error.WriteLine("[Pyro VM] invalid .pyro file (magic)");
            Environment.Exit(1);
        }

        byte ver = data[4];
        if (ver != 2 && ver != 3) {
            Console.Error.WriteLine("[Pyro VM] unsupported .pyro version (expected v2 or v3)");
            Environment.Exit(1);
        }
        byte flags = data[5];
        var p = new Program { Sandboxed = (flags & 0x04) != 0 };
        int pos = 6;

        ushort nconsts = (ushort)(data[pos] | (data[pos + 1] << 8));
        pos += 2;
        for (int i = 0; i < nconsts; i++) {
            byte tag = data[pos++];
            switch (tag) {
                case 1: { // INT
                    long val = BitConverter.ToInt64(data, pos);
                    pos += 8;
                    p.Consts.Add(Value.FromInt(val));
                    break;
                }
                case 2: { // FLT
                    double val = BitConverter.ToDouble(data, pos);
                    pos += 8;
                    p.Consts.Add(Value.FromFloat(val));
                    break;
                }
                case 3: { // STR
                    uint len = (ver >= 3)
                        ? (uint)(data[pos] | (data[pos + 1] << 8) | (data[pos + 2] << 16) | (data[pos + 3] << 24))
                        : (uint)(data[pos] | (data[pos + 1] << 8));
                    pos += (ver >= 3) ? 4 : 2;
                    string str = Encoding.UTF8.GetString(data, pos, (int)len);
                    pos += (int)len;
                    p.Consts.Add(Value.FromStr(str));
                    break;
                }
                case 4: { // BOOL
                    p.Consts.Add(Value.FromBool(data[pos++] != 0));
                    break;
                }
                default:
                    Console.Error.WriteLine("[Pyro VM] unknown constant tag");
                    Environment.Exit(1);
                    break;
            }
        }

        ushort nfuncs = (ushort)(data[pos] | (data[pos + 1] << 8));
        pos += 2;
        for (int i = 0; i < nfuncs; i++) {
            ushort nameidx = (ushort)(data[pos] | (data[pos + 1] << 8));
            pos += 2;
            uint entry = (uint)(data[pos] | (data[pos + 1] << 8) | (data[pos + 2] << 16) | (data[pos + 3] << 24));
            pos += 4;
            byte nparams = data[pos++];
            ushort nlocals = (ushort)(data[pos] | (data[pos + 1] << 8));
            pos += 2;
            p.Funcs.Add(new FuncInfo {
                Name = p.Consts[nameidx].ToString(),
                Entry = entry,
                NParams = nparams,
                NLocals = nlocals
            });
        }

        p.EntryFn = (ushort)(data[pos] | (data[pos + 1] << 8));
        pos += 2;

        uint codelen = (uint)(data[pos] | (data[pos + 1] << 8) | (data[pos + 2] << 16) | (data[pos + 3] << 24));
        pos += 4;
        NeedBytes(data, pos, codelen, "code section");
        p.Code = new byte[codelen];
        Buffer.BlockCopy(data, pos, p.Code, 0, (int)codelen);
        pos += (int)codelen;

        if ((flags & 0x01) != 0) {
            byte k = 0x5A;
            for (int i = 0; i < p.Code.Length; i++) {
                byte b = (byte)(p.Code[i] ^ k);
                p.Code[i] = b;
                k = (byte)((k * 31 + 7 + b) & 0xFF);
            }
        }

        if ((flags & 0x02) != 0 && pos < data.Length) {
            uint ndbg = (uint)(data[pos] | (data[pos + 1] << 8) | (data[pos + 2] << 16) | (data[pos + 3] << 24));
            pos += 4;
            for (int i = 0; i < ndbg; i++) {
                uint dpc = (uint)(data[pos] | (data[pos + 1] << 8) | (data[pos + 2] << 16) | (data[pos + 3] << 24));
                pos += 4;
                uint dline = (uint)(data[pos] | (data[pos + 1] << 8) | (data[pos + 2] << 16) | (data[pos + 3] << 24));
                pos += 4;
                p.Dbg.Add(new DebugEntry { PC = dpc, Line = dline });
            }
        }

        if ((flags & 0x08) != 0 && pos < data.Length) {
            uint nassets = (uint)(data[pos] | (data[pos + 1] << 8) | (data[pos + 2] << 16) | (data[pos + 3] << 24));
            pos += 4;
            for (int i = 0; i < nassets; i++) {
                uint nl = (uint)(data[pos] | (data[pos + 1] << 8) | (data[pos + 2] << 16) | (data[pos + 3] << 24));
                pos += 4;
                string aname = Encoding.UTF8.GetString(data, pos, (int)nl);
                pos += (int)nl;
                uint dl = (uint)(data[pos] | (data[pos + 1] << 8) | (data[pos + 2] << 16) | (data[pos + 3] << 24));
                pos += 4;
                NeedBytes(data, pos, dl, "asset");
                byte[] blob = new byte[dl];
                Buffer.BlockCopy(data, pos, blob, 0, (int)dl);
                pos += (int)dl;
                p.Assets[aname] = blob;
            }
        }

        return p;
    }
}

public static class EntryPoint {
    public static int ArgsStartIdx = 2;
    private static byte[] EmbeddedProgram() {
        string exe = Environment.ProcessPath;
        if (string.IsNullOrEmpty(exe) || !File.Exists(exe)) return null;
        try {
            using var fs = new FileStream(exe, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
            const long trailer = 16;
            if (fs.Length < trailer) return null;
            fs.Seek(fs.Length - trailer, SeekOrigin.Begin);
            byte[] tail = new byte[trailer];
            if (fs.Read(tail, 0, (int)trailer) != trailer) return null;
            if (Encoding.ASCII.GetString(tail, 8, 8) != "PYROBND1") return null;
            long n = ((long)tail[0] << 56) | ((long)tail[1] << 48) | ((long)tail[2] << 40) | ((long)tail[3] << 32) |
                     ((long)tail[4] << 24) | ((long)tail[5] << 16) | ((long)tail[6] << 8)  | (long)tail[7];
            long avail = fs.Length - trailer;
            if (n <= 0 || n > avail) {
                Console.Error.WriteLine($"[Pyro VM] this executable carries a corrupt bundle: it claims {n} bytes of bytecode but only {avail} are available");
                Environment.Exit(1);
            }
            fs.Seek(avail - n, SeekOrigin.Begin);
            byte[] payload = new byte[n];
            int read = 0;
            while (read < n) {
                int got = fs.Read(payload, read, (int)n - read);
                if (got <= 0) {
                    Console.Error.WriteLine("[Pyro VM] this executable carries an unreadable bundle");
                    Environment.Exit(1);
                }
                read += got;
            }
            if (n < 4 || payload[0] != (byte)'P' || payload[1] != (byte)'Y' || payload[2] != (byte)'R' || payload[3] != (byte)'O') {
                Console.Error.WriteLine("[Pyro VM] this executable carries a corrupt bundle: the payload is not Pyro bytecode");
                Environment.Exit(1);
            }
            return payload;
        } catch {
            return null;
        }
    }
    public static int Main(string[] args) {
        byte[] bytes = EmbeddedProgram(); if (bytes == null && args.Length < 1) {
            Console.Error.WriteLine("[Pyro VM C#] usage: pyrovm_cs program.pyro");
            return 1;
        }

        // path handled below
        string path = bytes == null ? args[0] : ""; if (bytes == null && !File.Exists(path)) {
            Console.Error.WriteLine("[Pyro VM C#] could not read: " + path);
            return 1;
        }

        if (bytes == null) bytes = File.ReadAllBytes(path); else ArgsStartIdx = 1;
        var program = VM.Load(bytes);
        var vm = new VM(program);
        vm.Run();

        return 0;
    }
}
