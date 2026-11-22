# SPDX-License-Identifier: GPL-3.0-or-later
#
# Reference instructions for the decoder test (known_words.inc): one of each EE instruction
# class, written for this project. Each line ends with the expected ARMSX2 table name.
# Assemble: mips64r5900el-ps2-elf-as -march=r5900 -mabi=n32 (numeric registers: n32 names
# differ from o32).
	.set noreorder
	.set nomacro
	.set noat
	.text
	addiu $sp, $sp, -32      # ADDIU
	daddiu $a0, $a1, 5       # DADDIU
	addi $8, $9, -7        # ADDI
	daddi $8, $9, 9        # DADDI
	slti $v0, $a0, -1        # SLTI
	sltiu $v0, $a0, 3        # SLTIU
	andi $10, $11, 0xff00    # ANDI
	ori $10, $11, 0x1234     # ORI
	xori $10, $11, 0xffff    # XORI
	lui $at, 0x8000          # LUI
	add $s0, $s1, $s2        # ADD
	addu $s0, $s1, $s2       # ADDU
	sub $s0, $s1, $s2        # SUB
	subu $s0, $s1, $s2       # SUBU
	and $a0, $a1, $a2        # AND
	or $a0, $a1, $a2         # OR
	xor $a0, $a1, $a2        # XOR
	nor $a0, $a1, $a2        # NOR
	slt $a0, $a1, $a2        # SLT
	sltu $a0, $a1, $a2       # SLTU
	dadd $a0, $a1, $a2       # DADD
	daddu $a0, $a1, $a2      # DADDU
	dsub $a0, $a1, $a2       # DSUB
	dsubu $a0, $a1, $a2      # DSUBU
	sll $8, $9, 3          # SLL
	srl $8, $9, 31         # SRL
	sra $8, $9, 4          # SRA
	sllv $8, $9, $10       # SLLV
	srlv $8, $9, $10       # SRLV
	srav $8, $9, $10       # SRAV
	dsll $8, $9, 3         # DSLL
	dsrl $8, $9, 3         # DSRL
	dsra $8, $9, 3         # DSRA
	dsll32 $8, $9, 3       # DSLL32
	dsrl32 $8, $9, 3       # DSRL32
	dsra32 $8, $9, 3       # DSRA32
	dsllv $8, $9, $10      # DSLLV
	dsrlv $8, $9, $10      # DSRLV
	dsrav $8, $9, $10      # DSRAV
	movz $v0, $v1, $a0       # MOVZ
	movn $v0, $v1, $a0       # MOVN
	mfhi $15                 # MFHI
	mthi $15                 # MTHI
	mflo $15                 # MFLO
	mtlo $15                 # MTLO
	mult $8, $9            # MULT
	multu $8, $9           # MULTU
	div $zero, $8, $9      # DIV
	divu $zero, $8, $9     # DIVU
	mfsa $12                 # MFSA
	mtsa $12                 # MTSA
	mtsab $12, 3             # MTSAB
	mtsah $12, 2             # MTSAH
	madd $8, $9            # MADD
	maddu $8, $9           # MADDU
	madd1 $8, $9           # MADD1
	maddu1 $8, $9          # MADDU1
	mult1 $10, $8, $9      # MULT1
	multu1 $10, $8, $9     # MULTU1
	div1 $zero, $8, $9     # DIV1
	divu1 $zero, $8, $9    # DIVU1
	mfhi1 $11                # MFHI1
	mthi1 $11                # MTHI1
	mflo1 $11                # MFLO1
	mtlo1 $11                # MTLO1
	lb $8, -4($sp)          # LB
	lbu $8, 4($sp)          # LBU
	lh $8, 6($sp)           # LH
	lhu $8, 6($sp)          # LHU
	lw $8, 8($sp)           # LW
	lwu $8, 8($sp)          # LWU
	lwl $8, 9($sp)          # LWL
	lwr $8, 6($sp)          # LWR
	ld $8, 16($sp)          # LD
	ldl $8, 23($sp)         # LDL
	ldr $8, 16($sp)         # LDR
	lq $8, 32($sp)          # LQ
	sb $8, 1($sp)           # SB
	sh $8, 2($sp)           # SH
	sw $8, 4($sp)           # SW
	swl $8, 7($sp)          # SWL
	swr $8, 4($sp)          # SWR
	sd $8, 8($sp)           # SD
	sdl $8, 15($sp)         # SDL
	sdr $8, 8($sp)          # SDR
	sq $8, 48($sp)          # SQ
	lwc1 $f2, 4($a0)         # LWC1
	swc1 $f2, 4($a0)         # SWC1
	lqc2 $vf3, 16($a0)       # LQC2
	sqc2 $vf3, 16($a0)       # SQC2
	cache 0x0b, 0($a0)       # CACHE
	pref 0, 0($a0)           # PREF
	syscall                  # SYSCALL
	break                    # BREAK
	sync                     # SYNC
	teq $8, $9             # TEQ
	tne $8, $9             # TNE
	tge $8, $9             # TGE
	tgeu $8, $9            # TGEU
	tlt $8, $9             # TLT
	tltu $8, $9            # TLTU
	teqi $8, 5              # TEQI
	tnei $8, 5              # TNEI
	tgei $8, 5              # TGEI
	tgeiu $8, 5             # TGEIU
	tlti $8, 5              # TLTI
	tltiu $8, 5             # TLTIU
1:	beq $a0, $a1, 1b         # BEQ
	nop                      # SLL
	bne $a0, $a1, 1b         # BNE
	nop                      # SLL
	blez $a0, 1b             # BLEZ
	nop                      # SLL
	bgtz $a0, 1b             # BGTZ
	nop                      # SLL
	bltz $a0, 1b             # BLTZ
	nop                      # SLL
	bgez $a0, 1b             # BGEZ
	nop                      # SLL
	beql $a0, $a1, 1b        # BEQL
	nop                      # SLL
	bnel $a0, $a1, 1b        # BNEL
	nop                      # SLL
	blezl $a0, 1b            # BLEZL
	nop                      # SLL
	bgtzl $a0, 1b            # BGTZL
	nop                      # SLL
	bltzl $a0, 1b            # BLTZL
	nop                      # SLL
	bgezl $a0, 1b            # BGEZL
	nop                      # SLL
	bltzal $a0, 1b           # BLTZAL
	nop                      # SLL
	bgezal $a0, 1b           # BGEZAL
	nop                      # SLL
	bltzall $a0, 1b          # BLTZALL
	nop                      # SLL
	bgezall $a0, 1b          # BGEZALL
	nop                      # SLL
	j 1b                     # J
	nop                      # SLL
	jal 1b                   # JAL
	nop                      # SLL
	jr $ra                   # JR
	nop                      # SLL
	jalr $ra, $25            # JALR
	nop                      # SLL
	jalr $24, $25            # JALR
	nop                      # SLL
	mfc0 $8, $12            # MFC0
	mtc0 $8, $12            # MTC0
	mfc0 $8, $9             # MFC0
	bc0f 1b                  # BC0F
	nop                      # SLL
	bc0t 1b                  # BC0T
	nop                      # SLL
	bc0fl 1b                 # BC0FL
	nop                      # SLL
	bc0tl 1b                 # BC0TL
	nop                      # SLL
	tlbr                     # TLBR
	tlbwi                    # TLBWI
	tlbwr                    # TLBWR
	tlbp                     # TLBP
	eret                     # ERET
	ei                       # EI
	di                       # DI
	mfc1 $8, $f1            # MFC1
	mtc1 $8, $f1            # MTC1
	cfc1 $8, $31            # CFC1
	ctc1 $8, $31            # CTC1
	bc1f 1b                  # BC1F
	nop                      # SLL
	bc1t 1b                  # BC1T
	nop                      # SLL
	bc1fl 1b                 # BC1FL
	nop                      # SLL
	bc1tl 1b                 # BC1TL
	nop                      # SLL
	add.s $f0, $f1, $f2      # ADD_S
	sub.s $f0, $f1, $f2      # SUB_S
	mul.s $f0, $f1, $f2      # MUL_S
	div.s $f0, $f1, $f2      # DIV_S
	sqrt.s $f0, $f2          # SQRT_S
	abs.s $f0, $f1           # ABS_S
	mov.s $f0, $f1           # MOV_S
	neg.s $f0, $f1           # NEG_S
	rsqrt.s $f0, $f1, $f2    # RSQRT_S
	adda.s $f1, $f2          # ADDA_S
	suba.s $f1, $f2          # SUBA_S
	mula.s $f1, $f2          # MULA_S
	madd.s $f0, $f1, $f2     # MADD_S
	msub.s $f0, $f1, $f2     # MSUB_S
	madda.s $f1, $f2         # MADDA_S
	msuba.s $f1, $f2         # MSUBA_S
	cvt.w.s $f0, $f1         # CVT_W
	cvt.s.w $f0, $f1         # CVT_S
	max.s $f0, $f1, $f2      # MAX_S
	min.s $f0, $f1, $f2      # MIN_S
	c.f.s $f1, $f2           # C_F
	c.eq.s $f1, $f2          # C_EQ
	c.lt.s $f1, $f2          # C_LT
	c.le.s $f1, $f2          # C_LE
	paddw $8, $9, $10      # PADDW
	psubb $8, $9, $10      # PSUBB
	pcgth $8, $9, $10      # PCGTH
	pmaxw $8, $9, $10      # PMAXW
	paddsw $8, $9, $10     # PADDSW
	pextlw $8, $9, $10     # PEXTLW
	ppacb $8, $9, $10      # PPACB
	pext5 $8, $10           # PEXT5
	ppac5 $8, $10           # PPAC5
	pabsw $8, $10           # PABSW
	pceqw $8, $9, $10      # PCEQW
	pminh $8, $9, $10      # PMINH
	padsbh $8, $9, $10     # PADSBH
	pextuw $8, $9, $10     # PEXTUW
	qfsrv $8, $9, $10      # QFSRV
	paddub $8, $9, $10     # PADDUB
	pmaddw $8, $9, $10     # PMADDW
	psllvw $8, $9, $10     # PSLLVW
	psrlvw $8, $9, $10     # PSRLVW
	pmfhi $8                # PMFHI
	pmflo $8                # PMFLO
	pinth $8, $9, $10      # PINTH
	pmultw $8, $9, $10     # PMULTW
	pdivw $9, $10           # PDIVW
	pcpyld $8, $9, $10     # PCPYLD
	pand $8, $9, $10       # PAND
	pxor $8, $9, $10       # PXOR
	phmadh $8, $9, $10     # PHMADH
	pexeh $8, $10           # PEXEH
	prevh $8, $10           # PREVH
	pmulth $8, $9, $10     # PMULTH
	pdivbw $9, $10          # PDIVBW
	pexew $8, $10           # PEXEW
	prot3w $8, $10          # PROT3W
	pmadduw $8, $9, $10    # PMADDUW
	psravw $8, $9, $10     # PSRAVW
	pmthi $8                # PMTHI
	pmtlo $8                # PMTLO
	pinteh $8, $9, $10     # PINTEH
	pmultuw $8, $9, $10    # PMULTUW
	pdivuw $9, $10          # PDIVUW
	pcpyud $8, $9, $10     # PCPYUD
	por $8, $9, $10        # POR
	pnor $8, $9, $10       # PNOR
	pexch $8, $10           # PEXCH
	pcpyh $8, $10           # PCPYH
	pexcw $8, $10           # PEXCW
	plzcw $8, $9           # PLZCW
	pmfhl.lw $8             # PMFHL
	pmthl.lw $8             # PMTHL
	psllh $8, $9, 3        # PSLLH
	psrlh $8, $9, 3        # PSRLH
	psrah $8, $9, 3        # PSRAH
	psllw $8, $9, 3        # PSLLW
	psrlw $8, $9, 3        # PSRLW
	psraw $8, $9, 3        # PSRAW
	qmfc2 $8, $vf1          # QMFC2
	qmtc2 $8, $vf1          # QMTC2
	cfc2 $8, $vi1           # CFC2
	ctc2 $8, $vi1           # CTC2
	qmfc2.i $8, $vf1        # QMFC2
	ctc2.i $8, $vi1         # CTC2
	bc2f 1b                  # BC2F
	nop                      # SLL
	bc2t 1b                  # BC2T
	nop                      # SLL
	bc2fl 1b                 # BC2FL
	nop                      # SLL
	bc2tl 1b                 # BC2TL
	nop                      # SLL
	vadd.xyzw $vf1, $vf2, $vf3     # VADD
	vaddx.xyz $vf1, $vf2, $vf3x    # VADDx
	vsubw.x $vf1, $vf2, $vf3w      # VSUBw
	vmul.xyzw $vf1, $vf2, $vf3     # VMUL
	vmulq.xyzw $vf1, $vf2, $Q      # VMULq
	vmuli.xyzw $vf1, $vf2, $I      # VMULi
	vmadd.xyzw $vf1, $vf2, $vf3    # VMADD
	vmaddz.xyzw $vf1, $vf2, $vf3z  # VMADDz
	vmax.xyzw $vf1, $vf2, $vf3     # VMAX
	vmini.xyzw $vf1, $vf2, $vf3    # VMINI
	vopmsub.xyz $vf1, $vf2, $vf3   # VOPMSUB
	viadd $vi1, $vi2, $vi3         # VIADD
	visub $vi1, $vi2, $vi3         # VISUB
	viaddi $vi1, $vi2, 3           # VIADDI
	viand $vi1, $vi2, $vi3         # VIAND
	vior $vi1, $vi2, $vi3          # VIOR
	vcallms 0x100                  # VCALLMS
	vcallmsr $vi27                 # VCALLMSR
	vadda.xyzw $ACC, $vf2, $vf3    # VADDA
	vmulax.xyzw $ACC, $vf2, $vf3x  # VMULAx
	vmaddaw.xyzw $ACC, $vf2, $vf3w # VMADDAw
	vopmula.xyz $ACC, $vf2, $vf3   # VOPMULA
	vitof0.xyzw $vf1, $vf2         # VITOF0
	vftoi4.xyzw $vf1, $vf2         # VFTOI4
	vabs.xyzw $vf1, $vf2           # VABS
	vclipw.xyz $vf2, $vf3w         # VCLIPw
	vnop                           # VNOP
	vmove.xyzw $vf1, $vf2          # VMOVE
	vmr32.xyzw $vf1, $vf2          # VMR32
	vlqi.xyzw $vf1, ($vi2++)       # VLQI
	vsqi.xyzw $vf1, ($vi2++)       # VSQI
	vlqd.xyzw $vf1, (--$vi2)       # VLQD
	vsqd.xyzw $vf1, (--$vi2)       # VSQD
	vdiv $Q, $vf1x, $vf2y          # VDIV
	vsqrt $Q, $vf2y                # VSQRT
	vrsqrt $Q, $vf1x, $vf2y        # VRSQRT
	vwaitq                         # VWAITQ
	vmtir $vi1, $vf2x              # VMTIR
	vmfir.xyzw $vf1, $vi2          # VMFIR
	vilwr.x $vi1, ($vi2)           # VILWR
	viswr.x $vi1, ($vi2)           # VISWR
	vrnext.xyzw $vf1, $R           # VRNEXT
	vrget.xyzw $vf1, $R            # VRGET
	vrinit $R, $vf1x               # VRINIT
	vrxor $R, $vf1x                # VRXOR
