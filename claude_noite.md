# Notas da noite (Claude) — UN5 recomp

## Estado inicial (17/10/2026 ~02:00)
- Backup do CSV: `Desktop\config.csv.bak-claude` (cópia do config.csv de 01:54).
- O exe existente (01:46) era anterior à última edição do CSV (01:54). Rodando ele:
  `[guest-branch:missing-target] JALR source=0x1198e4 target=0x1e78d0` e travava aí
  (pc parado em 0x1e78d0). O CSV já tinha `FUN_001e78d0` e os .cpp já estavam sincronizados,
  só faltava compilar.
- Varredura de buracos no CSV: não sobrou nenhum buraco referenciado (jal / lui+addiu / ponteiro)
  com cara de início de função (o único hit, 0x203a78, é padding). Nada adicionado.

## Iterações
1. Build com FUN_001e78d0 (sem mudanças minhas no CSV/TOML). Minha build (02:04) colidiu com a build
   que o usuário já tinha iniciado no VS (01:56): falhou com C1083 "Permission denied" no
   unity_34_cxx.cxx.obj. Parei a minha tarefa; a do usuário continua. A janela do PS2Recomp que abriu
   às ~02:02 foi meu teste de 75 s com o exe antigo.
2. Build do usuário (03:05) passou do 0x1e78d0 e foi até o IOP carregar CRI_ADXI.IRX, e aí:
   `0xC00000FD Stack overflow` no host. Peguei a pilha com um mini-debugger (ctypes, no scratchpad):
   ENTRYPOINT → FUN_001c5da0 → FUN_001c1c40 → FUN_00133c80 → FUN_0013e998 → addDevice →
   FUN_00130560 → `__chkstk`. Só 6 frames: o problema é o frame gigante de FUN_00130560
   (o .cpp tinha 8,5 MB!), não recursão.
   Causa: linhas erradas no config.csv, em thunks de tail-call (`j alvo`), cujo End foi colocado
   no endereço de destino do `j`:
   - `FUN_00130560,0x00130560,0x00149AF8,32` → `FUN_00130560,0x00130560,0x00130578,24`
   - `FUN_0013b978,0x0013B978,0x0013E5A8,28` → `FUN_0013b978,0x0013B978,0x0013B98C,20`
     e adicionadas as duas funções que ficavam escondidas embaixo dela:
     `FUN_0013b990,0x0013B990,0x0013B9A4,20` (thunk j 0x13e5a8) e
     `FUN_0013b9a8,0x0013B9A8,0x0013BAA0,248`.
   - Outras sobreposições que vi e NÃO mexi (fora do segmento de código carregado, 0x819xxx):
     `FUN_00819b10` (End 0x819BA0 passa por cima de FUN_00819b70) e `FUN_00819be0`
     (End 0x819CAC passa por cima de FUN_00819c10..c80).
   - Obs.: `ps2xRuntime\src\runner\entry_5e6810_0x617a80.cpp` (15 MB) e a cópia em out\recomp_stage
     são sobra de uma geração antiga (16/10 21:58); o recompilador atual não gera mais e ele não está
     em register_functions.cpp. Só pesa na compilação. Não apaguei — pode remover se quiser.
3. Build minha (05:05) com a correção: stack overflow resolvido. O jogo passa a gerar frames
   (`[frame:upload] ... 512x512`) e o IOP loga `unhandled import libsd:4/5` (sceSdInit/SetParam,
   devolvem 0; não trava). Novo erro: `missing-target 0x147848` (JALR em 0x13ea40, dentro de addDevice).
   0x147848 é uma função de 6 instruções (lui/lui/addiu/addiu/jr ra/lw) que ficava escondida pelo
   antigo FUN_00130560. Meu filtro anterior perdia isso (jr ra só na 5ª instrução).
   Refiz a varredura: todo buraco do CSV referenciado por jal / lui+addiu / ponteiro, dividido em
   blocos terminados em `jr ra`. Adicionei **102 funções** (lista em `claude_novas_funcoes.txt`),
   todas verificadas sem branch para fora do próprio corpo. Backup antes disso:
   scratchpad + o `.bak-claude` original.
   Buracos que deixei de fora de propósito:
   - 0x1687EC–0x168B60: handlers de exceção do kernel (usam k0/k1, eret) — não é código de jogo.
   - 0x149278: laço de espera com nops que continua dentro de FUN_001492c0 (Ghidra cortou errado);
     só mexo se aparecer no log.
   - 0x40FB20–0x4106D8: parece dado/código de IOP/kernel (instruções inválidas, ponteiros no meio).
   - regiões grandes 0x3D575C–0x40F9F0, 0x410CE8–0x5E3A00, 0x5E7204+: dados.
