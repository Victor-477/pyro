# PYROA Binary Format — AI-Native Compiled Agent Instructions (v1)

`.pyroa` (**Pyro Agent**) is Burnout's compiled instruction format designed specifically for **AI agents and LLMs** — replacing verbose human-oriented Markdown prompts with a compact, tamper-evident, machine-native symbolic instruction binary.

## Why `.pyroa` instead of raw Markdown?

1. **Token efficiency (typically 35–65% smaller than Markdown):** strips decorative headings (`###`), horizontal rules, prose filler, redundant table borders, and interns repeated domain terms into a symbol table (`$0`, `$1`, ...).
2. **Semantic priority & safety separation:** distinguishes hard prohibitions (`!DENY:`), P0/P1 mandatory rules (`!RULE[P0]:`), goals (`!GOAL:`), workflows (`!FLOW:a>>>b>>>c`), typed tools (`!TOOL:`), schemas (`!SCHEMA:`), skills (`!SKILL:`), and least-privilege capabilities (`!PERM:`).
3. **Dual-output companion to `.pyro`:** compiling an AI-enabled `.cryo` program produces **both** `<name>.pyro` (executable VM bytecode) **and** `<name>.pyroa` (all agent instructions, tools, schemas, skills, permissions, and a cryptographic `@BSHA:` link to the exact `.pyro` binary).
4. **Tamper-evident integrity:** every `.pyroa` carries a 64-byte ASCII SHA-256 integrity footer over its flags, dictionary, and instruction stream, preventing silent prompt-injection tampering on disk.

## Binary Layout (little-endian)

```
Offset  Size   Field
------  -----  --------------------------------------------------
0       5      Magic: "PYROA" (0x50 0x59 0x52 0x4F 0x41)
5       1      Version: 0x01
6       1      Flags:
                 bit0 (0x01) = has_dict (interned symbol table)
                 bit1 (0x02) = from_cryo (companion to .pyro; 0 = from .md)
                 bit2 (0x04) = has_tools
                 bit3 (0x08) = has_schemas
                 bit4 (0x10) = has_perms
                 bit5 (0x20) = has_sha256 (integrity footer present)
7       1      Reserved: 0x00
8       4      u32 raw_bytes (source instruction bytes before optimization)
12      4      u32 ir_len (byte length of PYROA-IR UTF-8 payload)
16      2      u16 ndict (number of interned terms)
18..    var    ndict entries: [ u16 term_len, utf8_bytes[term_len] ]
...     ir_len PYROA-IR UTF-8 symbolic instruction stream
end-64  64     ASCII hex SHA-256 of:
               "PYROA1|" + str(flags) + "|" + "|".join(dict) + "|" + ir_text
```

## PYROA-IR Symbolic Dialect (AI-Native)

```text
PYROA/1
@SRC:order_agent.cryo @MODE:cryo @BIN:order_agent.pyro @BSHA:9f3a...
@ROLE:Autonomous ERP order auditor
!GOAL:Validate orders and return typed JSON risk scores
!RULE[P0]:Verify every invoice total using decimal math
!DENY:Never write outside ./out or call remote http:// URLs
!TOOL:calc_risk(high:int,med:int)->int
!SCHEMA:RiskReport{status:string,score:int}
!SKILL:Auditor{focus=least-privilege}
!PERM:read=./data
!FLOW:parse_input>>>audit_rules>>>emit_json
!CTX:env=production
```

## CLI Usage

```bash
# Compile Markdown instructions -> .pyroa (100% native or Python driver)
burnout build agent_playbook.md -o agent_playbook.pyroa
python Burnout/cryoc.py agent_playbook.md -o agent_playbook.pyroa

# Compile Cryo AI agent -> dual output (.pyro + .pyroa)
burnout build agent.cryo -o agent.pyro
python Burnout/cryoc.py agent.cryo --backend pyro -o agent.pyro

# Inspect, verify integrity, or decode to AI-native prompt dialect
burnout pyroa inspect agent.pyroa [--json]
burnout pyroa verify agent.pyroa
burnout pyroa decode agent.pyroa
```
