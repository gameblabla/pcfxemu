/* V810 Emulator
 *
 * Copyright (C) 2006 David Tucker
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */


    // Macro test taken from http://gcc.gnu.org/viewcvs/trunk/gcc/testsuite/gcc.dg/20020919-1.c?view=markup&pathrev=142696
    //#if defined (__powerpc__) || defined (__PPC__) || defined (__ppc__)	|| defined (__POWERPC__) || defined (PPC) || defined (_IBMR2)
    //	v810_timestamp_t timestamp_rl asm("15") = v810_timestamp;
    //#elif defined(__x86_64__)
    //	v810_timestamp_t timestamp_rl asm("r11") = v810_timestamp;
    //#else
	v810_timestamp_t timestamp_rl = v810_timestamp;
    //#endif

    uint32 opcode;
    uint32 tmp2;
    int val = 0;


    #define ADDCLOCK(__n) { timestamp += __n; }

    #ifdef V810_PROFILE
    #define V810_PROF_OPCODE(o) v810_prof_opcode(o)
    #define V810_PROF_BRANCH(t) v810_prof_branch(t)
    #define V810_PROF_FLAGSTALL(hit) v810_prof_flagstall(hit)
    #else
    #define V810_PROF_OPCODE(o)
    #define V810_PROF_BRANCH(t)
    #define V810_PROF_FLAGSTALL(hit)
    #endif

    /* Flag-use pipeline stall: +2 cycles when this (flag-reading) instruction
     * immediately follows a flag-writing one. See v810_cpu.c op_writes_flags[]. */
    #ifdef V810_PROFILE
    #define KT_FLAG_STALL(n) { v810kt_flag += (n); }
    #else
    #define KT_FLAG_STALL(n)
    #endif
    /* a flag reader waits until the flags are ready, `early` clk before that for STSR PSW (see op_flag_lat in v810_cpu.c) */
    #define V810_FLAG_WAIT(early) { const int32 st_ = (int32)(v810_flags_ready - (early) - timestamp); \
                                   if(st_ > 0) { ADDCLOCK(st_); V810_PROF_FLAGSTALL(1); KT_FLAG_STALL(st_) } else { V810_PROF_FLAGSTALL(0); } }
    #define V810_FLAG_STALL()   V810_FLAG_WAIT(0)
    /* the end of an instruction: when its flags and the register it wrote are ready */
    #define V810_FLAG_TRACK()   { const uint8 fl_ = op_flag_lat[opcode & 0xFF];						\
                                  v810_flagset = fl_ != 0;									\
                                  if(fl_) v810_flags_ready = timestamp_rl + ((opcode >> 1) == 0x3E ? v810_flag_lat_fpp : fl_ - 1); \
                                  if(v810_wreg > 0)										\
                                  {												\
                                   const unsigned o_ = (opcode >> 1) & 0x3F;							\
                                   v810_wready_reg[1] = v810_wready_reg[0]; v810_wready_ts[1] = v810_wready_ts[0];		\
                                   v810_wready_reg[0] = v810_wreg;								\
                                   v810_wready_ts[0] = timestamp_rl + ((o_ == 0x30 || o_ == 0x31 || o_ == 0x33) ? 4 : 3);	\
                                  }												\
                                  KT_WREG_REC(v810_wreg) v810_wreg = -1; }
    /* a load's address generation waits for its base register */
    #define V810_AGEN_WAIT(b)   { int32 aw_ = 0;										\
                                  if(v810_wready_reg[0] == (int)(b)) aw_ = (int32)(v810_wready_ts[0] - timestamp);		\
                                  else if(v810_wready_reg[1] == (int)(b)) aw_ = (int32)(v810_wready_ts[1] - timestamp);	\
                                  KT_AGEN_REC(aw_ > 0 ? aw_ : 0, (b)) if(aw_ > 0) ADDCLOCK(aw_); }

    #define CHECK_HALTED();	{ if(Halted && timestamp < next_event_ts) { timestamp = next_event_ts; } }

    while(Running)
    {
     #ifdef RB_DEBUGMODE
     uint32 old_PC = RB_GETPC();
     #endif
     uint32 tmpop;

     //assert(timestamp_rl <= next_event_ts);

     if(!IPendingCache)
     {
      if(Halted)
      {
       timestamp_rl = next_event_ts;
      }
      else if(in_bstr)
      {
       tmpop = in_bstr_to;
       opcode = tmpop >> 9;
       goto op_BSTR;
      }
     }

     while(timestamp_rl < next_event_ts)
     {
	#ifdef RB_DEBUGMODE
	old_PC = RB_GETPC();
	#endif

        P_REG[0] = 0; //Zero the Zero Reg!!!

	RB_CPUHOOK(RB_GETPC());

	/* Address trap (V810 manual: ADTRE, PSW.AE): with AE set, the instruction that starts at ADTRE raises exception
	 * FFC0 (handler 0xFFFFFFC0) before it runs; EIPC = its address, EIPSW keeps AE, the handler runs with AE clear.
	 * An address inside a 32-bit instruction never matches.  Console: FE_game hwtest4 page 1 (a) (capture 2026-12-12,
	 * hw_test/test1.png): 16-bit 1st / 2nd and 32-bit targets trap once with ECR FFC0, EIPC offset 0, EIPSW.AE 1,
	 * handler PSW.AE 0; mid-instruction 0 traps. */
	if(__builtin_expect((S_REG[PSW] & PSW_AE) != 0, 0) && !in_bstr && RB_GETPC() == S_REG[ADDTRE])
	{
	 Exception(ADDR_TRAP_HANDLER_ADDR, ECODE_ADDR_TRAP);
	 v810_flagset = 0;
	 if(Halted) timestamp_rl = next_event_ts;
	 continue;
	}

	{
	 //printf("%08x\n", RB_GETPC());
	 {
	  v810_timestamp_t timestamp = timestamp_rl;

	  tmpop = RB_RDOP(0, 0);

	  /* taken branch to a 4n+2 target: +1 only if the instruction there is 32-bit (formats IV-VII, opcode >= 0x28) */
	  if(v810_bt2) { v810_bt2 = 0; if((tmpop >> 10) >= 0x28) { timestamp++;
	  #ifdef V810_PROFILE
	   v810kt_bt2++;
	  #endif
	  } }

	  timestamp_rl = timestamp;
	 }

       	 opcode = (tmpop >> 9) | IPendingCache;

	 V810_PROF_OPCODE(opcode);

	 //printf("%02x\n", opcode >> 1);

          #ifdef _MSC_VER
             #include "v810_op_table_msvc.inc"
          #else
             static const void *const op_goto_table[256] =
             {
                #include "v810_op_table.inc"
             };

             goto *op_goto_table[opcode];
             #endif

	// Bit string subopcodes
        #define DO_AM_BSTR()							\
            const uint32 arg1 = (tmpop >> 5) & 0x1F;				\
            const uint32 arg2 = (tmpop & 0x1F);					\
            RB_INCPCBY2();


        #define DO_AM_FPP()							\
            const uint32 arg1 = (tmpop >> 5) & 0x1F;				\
            const uint32 arg2 = (tmpop & 0x1F);					\
            const uint32 arg3 = ((RB_RDOP(2, 2) >> 10)&0x3F);			\
	    RB_INCPCBY4();


        #define DO_AM_UDEF()					\
            RB_INCPCBY2();

        #define DO_AM_I()					\
            const uint32 arg1 = tmpop & 0x1F;			\
            const uint32 arg2 = (tmpop >> 5) & 0x1F;		\
            RB_INCPCBY2();

	#define DO_AM_II() DO_AM_I();


        #define DO_AM_IV()					\
	    const uint32 arg1 = ((tmpop & 0x000003FF) << 16) | RB_RDOP(2, 2);	\


        #define DO_AM_V()					\
            const uint32 arg3 = (tmpop >> 5) & 0x1F;		\
            const uint32 arg2 = tmpop & 0x1F;			\
            const uint32 arg1 = RB_RDOP(2, 2);	\
            RB_INCPCBY4();


        #define DO_AM_VIa()					\
            const uint32 arg1 = RB_RDOP(2, 2);	\
            const uint32 arg2 = tmpop & 0x1F;			\
            const uint32 arg3 = (tmpop >> 5) & 0x1F;		\
            RB_INCPCBY4();						\


        #define DO_AM_VIb()					\
            const uint32 arg1 = (tmpop >> 5) & 0x1F;		\
            const uint32 arg2 = RB_RDOP(2, 2);	\
            const uint32 arg3 = (tmpop & 0x1F);			\
            RB_INCPCBY4();					\

        #define DO_AM_IX()					\
            const uint32 arg1 = (tmpop & 0x1);			\
            RB_INCPCBY2();					\

        #define DO_AM_III()					\
            const uint32 arg1 = tmpop & 0x1FE;

	#include "v810_do_am.h"

	 #define BEGIN_OP(meowtmpop) { op_##meowtmpop: v810_timestamp_t timestamp = timestamp_rl; DO_##meowtmpop ##_AM();
	 #define END_OP()		timestamp_rl = timestamp; goto OpFinished; }
	 #define END_OP_SKIPLO()       	timestamp_rl = timestamp; goto OpFinishedSkipLO; }

	BEGIN_OP(MOV);
	    ADDCLOCK(1);
            SetPREG(arg2, P_REG[arg1]);
	END_OP();


	BEGIN_OP(ADD);
             ADDCLOCK(1);
             uint32 temp = P_REG[arg2] + P_REG[arg1];

             SetFlag(PSW_OV, ((P_REG[arg2]^(~P_REG[arg1]))&(P_REG[arg2]^temp))&0x80000000);
             SetFlag(PSW_CY, temp < P_REG[arg2]);

             SetPREG(arg2, temp);
	     SetSZ(P_REG[arg2]);
	END_OP();


	BEGIN_OP(SUB);
             ADDCLOCK(1);
	     uint32 temp = P_REG[arg2] - P_REG[arg1];

             SetFlag(PSW_OV, ((P_REG[arg2]^P_REG[arg1])&(P_REG[arg2]^temp))&0x80000000);
             SetFlag(PSW_CY, temp > P_REG[arg2]);

	     SetPREG(arg2, temp);
	     SetSZ(P_REG[arg2]);
	END_OP();


	BEGIN_OP(CMP);
             ADDCLOCK(1);
 	     uint32 temp = P_REG[arg2] - P_REG[arg1];

	     SetSZ(temp);
             SetFlag(PSW_OV, ((P_REG[arg2]^P_REG[arg1])&(P_REG[arg2]^temp))&0x80000000);
	     SetFlag(PSW_CY, temp > P_REG[arg2]);
	END_OP();


	BEGIN_OP(SHL);
            ADDCLOCK(1);
            val = P_REG[arg1] & 0x1F;

            // set CY before we destroy the regisrer info....
            SetFlag(PSW_CY, (val != 0) && ((P_REG[arg2] >> (32 - val))&0x01) );
	    SetFlag(PSW_OV, FALSE);
            SetPREG(arg2, P_REG[arg2] << val);
	    SetSZ(P_REG[arg2]);
	END_OP();

	BEGIN_OP(SHR);
            ADDCLOCK(1);
            val = P_REG[arg1] & 0x1F;
            // set CY before we destroy the regisrer info....
            SetFlag(PSW_CY, (val) && ((P_REG[arg2] >> (val-1))&0x01));
	    SetFlag(PSW_OV, FALSE);
	    SetPREG(arg2, P_REG[arg2] >> val);
	    SetSZ(P_REG[arg2]);
	END_OP();

	BEGIN_OP(JMP);

	    (void)arg2;		// arg2 is unused.

            ADDCLOCK(V810_TAKEN_CLK + V810_BUSY_CLK); v810_busy = 0;
            RB_SETPC((P_REG[arg1] & 0xFFFFFFFE));
	    if(RB_AccurateMode)
	     BRANCH_ALIGN_CHECK(PC);
	    V810_CheckBIOSJump(RB_GETPC());
	    RB_ADDBT(old_PC, RB_GETPC(), 0);
	END_OP();

	BEGIN_OP(SAR);
            ADDCLOCK(1);
            val = P_REG[arg1] & 0x1F;

	    SetFlag(PSW_CY, (val) && ((P_REG[arg2]>>(val-1))&0x01) );
	    SetFlag(PSW_OV, FALSE);

	    SetPREG(arg2, (uint32) ((int32)P_REG[arg2] >> val));

	    SetSZ(P_REG[arg2]);
	END_OP();

	BEGIN_OP(OR);
            ADDCLOCK(1);
            SetPREG(arg2, P_REG[arg1] | P_REG[arg2]);
	    SetFlag(PSW_OV, FALSE);
	    SetSZ(P_REG[arg2]);
	END_OP();

	BEGIN_OP(AND);
            ADDCLOCK(1);
            SetPREG(arg2, P_REG[arg1] & P_REG[arg2]);
	    SetFlag(PSW_OV, FALSE);
	    SetSZ(P_REG[arg2]);
	END_OP();

	BEGIN_OP(XOR);
            ADDCLOCK(1);
	    SetPREG(arg2, P_REG[arg1] ^ P_REG[arg2]);
	    SetFlag(PSW_OV, FALSE);
	    SetSZ(P_REG[arg2]);
	END_OP();

	BEGIN_OP(NOT);
            ADDCLOCK(1);
	    SetPREG(arg2, ~P_REG[arg1]);
	    SetFlag(PSW_OV, FALSE);
	    SetSZ(P_REG[arg2]);
	END_OP();

	BEGIN_OP(MOV_I);
            ADDCLOCK(1);
            SetPREG(arg2,sign_5(arg1));
	END_OP();

	BEGIN_OP(ADD_I);
             ADDCLOCK(1);
             uint32 temp = P_REG[arg2] + sign_5(arg1);

             SetFlag(PSW_OV, ((P_REG[arg2]^(~sign_5(arg1)))&(P_REG[arg2]^temp))&0x80000000);
	     SetFlag(PSW_CY, (uint32)temp < P_REG[arg2]);

             SetPREG(arg2, (uint32)temp);
	     SetSZ(P_REG[arg2]);
	END_OP();


	BEGIN_OP(SETF);
		/* FE_game hwtest6 page 3 & hwtest page 12 (console 2026-12-12): SETF is 1 clk with no flag stall,
		 * except the first SETF executed after a taken branch costs +1 clk (S1=23, S2=22, S3=15, S5=23;
		 * hwtest6 SETF n=0..16: 6, 8, 9, 11, 15, 23; SETF+NOP: 6, 9, 11, 15, 23, 39). */
		ADDCLOCK(1 + v810_setf_post_branch);
		v810_setf_post_branch = 0;
		V810_PROF_FLAGSTALL(0);

		P_REG[arg2] = 0;

		switch (arg1 & 0x0F)
		{
			case COND_V:
				if (TESTCOND_V) P_REG[arg2] = 1;
				break;
			case COND_C:
				if (TESTCOND_C) P_REG[arg2] = 1;
				break;
			case COND_Z:
				if (TESTCOND_Z) P_REG[arg2] = 1;
				break;
			case COND_NH:
				if (TESTCOND_NH) P_REG[arg2] = 1;
				break;
			case COND_S:
				if (TESTCOND_S) P_REG[arg2] = 1;
				break;
			case COND_T:
				P_REG[arg2] = 1;
				break;
			case COND_LT:
				if (TESTCOND_LT) P_REG[arg2] = 1;
				break;
			case COND_LE:
				if (TESTCOND_LE) P_REG[arg2] = 1;
				break;
			case COND_NV:
				if (TESTCOND_NV) P_REG[arg2] = 1;
				break;
			case COND_NC:
				if (TESTCOND_NC) P_REG[arg2] = 1;
				break;
			case COND_NZ:
				if (TESTCOND_NZ) P_REG[arg2] = 1;
				break;
			case COND_H:
				if (TESTCOND_H) P_REG[arg2] = 1;
				break;
			case COND_NS:
				if (TESTCOND_NS) P_REG[arg2] = 1;
				break;
			case COND_F:
				//always false! do nothing more
				break;
			case COND_GE:
				if (TESTCOND_GE) P_REG[arg2] = 1;
				break;
			case COND_GT:
				if (TESTCOND_GT) P_REG[arg2] = 1;
				break;
		}
	END_OP();

	BEGIN_OP(CMP_I);
             ADDCLOCK(1);
	     uint32 temp = P_REG[arg2] - sign_5(arg1);

	     SetSZ(temp);
             SetFlag(PSW_OV, ((P_REG[arg2]^(sign_5(arg1)))&(P_REG[arg2]^temp))&0x80000000);
	     SetFlag(PSW_CY, temp > P_REG[arg2]);
	END_OP();

	BEGIN_OP(SHR_I);
            ADDCLOCK(1);
	    SetFlag(PSW_CY, arg1 && ((P_REG[arg2] >> (arg1-1))&0x01) );
            // set CY before we destroy the regisrer info....
            SetPREG(arg2, P_REG[arg2] >> arg1);
	    SetFlag(PSW_OV, FALSE);
	    SetSZ(P_REG[arg2]);
	END_OP();

	BEGIN_OP(SHL_I);
            ADDCLOCK(1);
            SetFlag(PSW_CY, arg1 && ((P_REG[arg2] >> (32 - arg1))&0x01) );
            // set CY before we destroy the regisrer info....

            SetPREG(arg2, P_REG[arg2] << arg1);
	    SetFlag(PSW_OV, FALSE);
	    SetSZ(P_REG[arg2]);
	END_OP();

	BEGIN_OP(SAR_I);
            ADDCLOCK(1);
 	    SetFlag(PSW_CY, arg1 && ((P_REG[arg2]>>(arg1-1))&0x01) );

            SetPREG(arg2, (uint32) ((int32)P_REG[arg2] >> arg1));

	    SetFlag(PSW_OV, FALSE);
	    SetSZ(P_REG[arg2]);
	END_OP();

	BEGIN_OP(LDSR);		// Loads a Sys Reg with the value in specified PR
             /* FE_game hwtest4 (console 2026-12-12): 'stsr psw; ldsr psw; bne (taken)' 15.0 clk, with a nop before the bne 16.0 (page 3);
              * a call of 'ldsr r6, chcw; nop; nop; jmp [lp]' with CHCW = 2, 32.8 against 16.8 at 1 clk (page 2);
              * Page 8 (b): 'stsr eipc; ldsr eipc' 2.1 clk (1 clk for LDSR), 'stsr adtre; ldsr adtre' 15.9 clk (15 clk for LDSR).
              * hwtest6 page 2 (console 2026-12-12): JMP loop with ldsr EIPC + ldsr EIPSW is 16.00 clk (EIPSW = 3 clk). */
             ADDCLOCK((arg1 & 0x1F) == PSW ? 11 : (arg1 & 0x1F) == CHCW ? 17 : (arg1 & 0x1F) == ADDTRE ? 15 : (arg1 & 0x1F) == EIPSW ? 3 : 1);

	     V810_SetSREG(&timestamp, arg1 & 0x1F, P_REG[arg2 & 0x1F]);
	END_OP();

	BEGIN_OP(STSR);		// Loads a PR with the value in specified Sys Reg
             if((arg1 & 0x1F) == PSW) V810_FLAG_WAIT(1);	// reading PSW flags (1 clk later than a Bcond: 'cmp; stsr psw' 3.1)
             ADDCLOCK(1);	// ?
             P_REG[arg2 & 0x1F] = GetSREG(arg1 & 0x1F);
	END_OP();

        BEGIN_OP(EI);
	    (void)arg1;         // arg1 is unused.
	    (void)arg2;         // arg2 is unused.
	    {
	     ADDCLOCK(1);
	     RB_DECPCBY2();
             Exception(INVALID_OP_HANDLER_ADDR, ECODE_INVALID_OP);
             CHECK_HALTED();
	    }
        END_OP();

	BEGIN_OP(DI);
            (void)arg1;         // arg1 is unused.
            (void)arg2;         // arg2 is unused.
            {
             ADDCLOCK(1);
	     RB_DECPCBY2();
             Exception(INVALID_OP_HANDLER_ADDR, ECODE_INVALID_OP);
             CHECK_HALTED();
            }
	END_OP();


	#define COND_BRANCH(cond)			\
		V810_FLAG_STALL();			\
		if(cond) 				\
		{ 					\
		 V810_PROF_BRANCH(1);			\
		 ADDCLOCK(V810_TAKEN_CLK + V810_BUSY_CLK); v810_busy = 0;	\
		 RB_PCRELCHANGE(sign_9(arg1) & 0xFFFFFFFE);	\
		 if(RB_AccurateMode)			\
		  BRANCH_ALIGN_CHECK(PC);		\
		 RB_ADDBT(old_PC, RB_GETPC(), 0);			\
		}					\
		else					\
		{					\
		 V810_PROF_BRANCH(0);			\
		 ADDCLOCK(1);				\
		 RB_INCPCBY2();				\
		}

	BEGIN_OP(BV);
		COND_BRANCH(TESTCOND_V);
	END_OP();


	BEGIN_OP(BL);
        	COND_BRANCH(TESTCOND_L);
	END_OP();

	BEGIN_OP(BE);
        	COND_BRANCH(TESTCOND_E);
	END_OP();

	BEGIN_OP(BNH);
          	COND_BRANCH(TESTCOND_NH);
	END_OP();

	BEGIN_OP(BN);
          	COND_BRANCH(TESTCOND_N);
	END_OP();

	BEGIN_OP(BR);
		// Unconditional: does not read a flag, so no flag-use stall (unlike Bcc).
		V810_PROF_BRANCH(1);
		ADDCLOCK(V810_TAKEN_CLK + V810_BUSY_CLK); v810_busy = 0;
		RB_PCRELCHANGE(sign_9(arg1) & 0xFFFFFFFE);
		if(RB_AccurateMode)
		 BRANCH_ALIGN_CHECK(PC);
		RB_ADDBT(old_PC, RB_GETPC(), 0);
	END_OP();

	BEGIN_OP(BLT);
          	COND_BRANCH(TESTCOND_LT);
	END_OP();

	BEGIN_OP(BLE);
          	COND_BRANCH(TESTCOND_LE);
	END_OP();

	BEGIN_OP(BNV);
          	COND_BRANCH(TESTCOND_NV);
	END_OP();

	BEGIN_OP(BNL);
          	COND_BRANCH(TESTCOND_NL);
	END_OP();

	BEGIN_OP(BNE);
          	COND_BRANCH(TESTCOND_NE);
	END_OP();

	BEGIN_OP(BH);
          	COND_BRANCH(TESTCOND_H);
	END_OP();

	BEGIN_OP(BP);
          	COND_BRANCH(TESTCOND_P);
	END_OP();

	BEGIN_OP(BGE);
          	COND_BRANCH(TESTCOND_GE);
	END_OP();

	BEGIN_OP(BGT);
          	COND_BRANCH(TESTCOND_GT);
	END_OP();

	BEGIN_OP(JR);
            ADDCLOCK(V810_TAKEN_CLK + V810_BUSY_CLK); v810_busy = 0;
            RB_PCRELCHANGE(sign_26(arg1) & 0xFFFFFFFE);
            if(RB_AccurateMode)
             BRANCH_ALIGN_CHECK(PC);
            V810_CheckBIOSJump(RB_GETPC());
            RB_ADDBT(old_PC, RB_GETPC(), 0);
	END_OP();

	BEGIN_OP(JAL);
            ADDCLOCK(V810_TAKEN_CLK + V810_BUSY_CLK); v810_busy = 0;
	    P_REG[31] = RB_GETPC() + 4;
            RB_PCRELCHANGE(sign_26(arg1) & 0xFFFFFFFE);
            if(RB_AccurateMode)
             BRANCH_ALIGN_CHECK(PC);
            V810_CheckBIOSJump(RB_GETPC());
            RB_ADDBT(old_PC, RB_GETPC(), 0);
	END_OP();

	BEGIN_OP(MOVEA);
            ADDCLOCK(1);
	    SetPREG(arg3, P_REG[arg2] + sign_16(arg1));
	END_OP();

	BEGIN_OP(ADDI);
             ADDCLOCK(1);
             uint32 temp = P_REG[arg2] + sign_16(arg1);

             SetFlag(PSW_OV, ((P_REG[arg2]^(~sign_16(arg1)))&(P_REG[arg2]^temp))&0x80000000);
	     SetFlag(PSW_CY, (uint32)temp < P_REG[arg2]);

             SetPREG(arg3, (uint32)temp);
	     SetSZ(P_REG[arg3]);
	END_OP();

	BEGIN_OP(ORI);
            ADDCLOCK(1);
            SetPREG(arg3, arg1 | P_REG[arg2]);
	    SetFlag(PSW_OV, FALSE);
	    SetSZ(P_REG[arg3]);
	END_OP();

	BEGIN_OP(ANDI);
            ADDCLOCK(1);
            SetPREG(arg3, (arg1 & P_REG[arg2]));
	    SetFlag(PSW_OV, FALSE);
	    SetSZ(P_REG[arg3]);
	END_OP();

	BEGIN_OP(XORI);
            ADDCLOCK(1);
	    SetPREG(arg3, arg1 ^ P_REG[arg2]);
	    SetFlag(PSW_OV, FALSE);
	    SetSZ(P_REG[arg3]);
	END_OP();

	BEGIN_OP(MOVHI);
            ADDCLOCK(1);
            SetPREG(arg3, (arg1 << 16) + P_REG[arg2]);
	END_OP();

	// LD.B
	BEGIN_OP(LD_B);
	     v810_busy = 1;
			V810_AGEN_WAIT(arg2);
		        ADDCLOCK(1);
			tmp2 = (sign_16(arg1)+P_REG[arg2])&0xFFFFFFFF;

			SetPREG(arg3, sign_8(MemRead8(&timestamp, tmp2)));

			//should be 3 clocks when executed alone, 2 when precedes another LD, or 1
			//when precedes an instruction with many clocks (I'm guessing FP, MUL, DIV, etc)
			if(lastop >= 0)
			{
				if(lastop == LASTOP_LD)
				{
				 ADDCLOCK(1);
				}
				else
				{
				 ADDCLOCK(2);
				}
			}
			lastop = LASTOP_LD;
	END_OP_SKIPLO();

	// LD.H
	BEGIN_OP(LD_H);
	     v810_busy = 1;
			V810_AGEN_WAIT(arg2);
                        ADDCLOCK(1);
			tmp2 = (sign_16(arg1)+P_REG[arg2]);
			V810_MISALIGN_CHK(tmp2, 2, "ld.h");
			tmp2 &= 0xFFFFFFFE;
		        SetPREG(arg3, sign_16(MemRead16(&timestamp, tmp2)));

		        if(lastop >= 0)
			{
                                if(lastop == LASTOP_LD)
				{
				 ADDCLOCK(1);
				}
                                else
				{
				 ADDCLOCK(2);
				}
                        }
			lastop = LASTOP_LD;
	END_OP_SKIPLO();


	// LD.W
	BEGIN_OP(LD_W);
	     v810_busy = 1;
			V810_AGEN_WAIT(arg2);
                        ADDCLOCK(1);

                        tmp2 = (sign_16(arg1)+P_REG[arg2]);
			V810_MISALIGN_CHK(tmp2, 4, "ld.w");
			tmp2 &= 0xFFFFFFFC;

	                if(MemReadBus32[tmp2 >> 24])
			{
			 SetPREG(arg3, MemRead32(&timestamp, tmp2));

			 if(lastop >= 0)
			 {
				if(lastop == LASTOP_LD)
				{
				 ADDCLOCK(1);
				}
				else
				{
				 ADDCLOCK(2);
				}
			 }
			}
			else
			{
			 uint32 rv;

			 rv = MemRead16(&timestamp, tmp2);
			 rv |= MemRead16(&timestamp, tmp2 | 2) << 16;

                         SetPREG(arg3, rv);

                         if(lastop >= 0)
                         {
                                if(lastop == LASTOP_LD)
				{
				 ADDCLOCK(3);
				}
                                else
				{
				 ADDCLOCK(4);
				}
                         }
			}
			lastop = LASTOP_LD;
	END_OP_SKIPLO();

	// ST.B
	BEGIN_OP(ST_B);
	     v810_busy = 1;
             V810_AGEN_WAIT(arg3);
             ADDCLOCK(1);
             MemWrite8(&timestamp, sign_16(arg2)+P_REG[arg3], P_REG[arg1] & 0xFF);

             if(lastop >= LASTOP_ST_B && lastop <= LASTOP_ST_W)	/* any store, not only the same width: see ST_W */
	     {
	      ADDCLOCK(1);
	     }
	     lastop = LASTOP_ST_B;
	END_OP_SKIPLO();

	// ST.H
	BEGIN_OP(ST_H);
	     v810_busy = 1;
             V810_AGEN_WAIT(arg3);
             ADDCLOCK(1);

             V810_MISALIGN_CHK(sign_16(arg2)+P_REG[arg3], 2, "st.h");
             MemWrite16(&timestamp, (sign_16(arg2)+P_REG[arg3])&0xFFFFFFFE, P_REG[arg1] & 0xFFFF);

             if(lastop >= LASTOP_ST_B && lastop <= LASTOP_ST_W)	/* any store, not only the same width: see ST_W */
	     {
	      ADDCLOCK(1);
	     }
	     lastop = LASTOP_ST_H;
	END_OP_SKIPLO();

	// ST.W
	BEGIN_OP(ST_W);
	     v810_busy = 1;
             V810_AGEN_WAIT(arg3);
             ADDCLOCK(1);
  	     tmp2 = (sign_16(arg2)+P_REG[arg3]);
	     V810_MISALIGN_CHK(tmp2, 4, "st.w");
	     tmp2 &= 0xFFFFFFFC;

	     if(MemWriteBus32[tmp2 >> 24])
	     {
	      MemWrite32(&timestamp, tmp2, P_REG[arg1]);

              /* a store right after a store costs 2 whatever the widths (V810 UM table 5-11 note 3 says 'the same instruction'):
               * FE_game hwtest4 page 3 (console 2026-12-12) 'st.b; st.h' and 'st.h; st.w' 4.0 clk a pair, like 'st.w; st.w' */
              if(lastop >= LASTOP_ST_B && lastop <= LASTOP_ST_W)
	      {
	       ADDCLOCK(1);
	      }
	     }
	     else
	     {
              MemWrite16(&timestamp, tmp2, P_REG[arg1] & 0xFFFF);
              MemWrite16(&timestamp, tmp2 | 2, P_REG[arg1] >> 16);

              if(lastop == LASTOP_ST_W)
	      {
	       ADDCLOCK(3);
	      }
	     }
	     lastop = LASTOP_ST_W;
	END_OP_SKIPLO();

	// IN.B
	BEGIN_OP(IN_B);
	     v810_busy = 1;
	    {
             ADDCLOCK(3);
             SetPREG(arg3, IORead8(&timestamp, sign_16(arg1)+P_REG[arg2]));
	    }
	    lastop = LASTOP_IN;
	END_OP_SKIPLO();


	// IN.H
	BEGIN_OP(IN_H);
	     v810_busy = 1;
	    {
             ADDCLOCK(3);
             V810_MISALIGN_CHK(sign_16(arg1)+P_REG[arg2], 2, "in.h");
             /* a misaligned in.h reads all ones on a console, not the port below it (FE_game hwtest2 page 1, 2026-12-07: in.h 0xFC1 -> 0000FFFF,
                in.w 0xFC2 -> FFFFFFFF, where this core used to return the timer counter at 0xFC0; misaligned RAM and ROM loads are masked as the
                V810 manual says, and none raises an exception).  The port is not accessed. */
             if((sign_16(arg1)+P_REG[arg2]) & 1) { SetPREG(arg3, 0xFFFF); }
             else { SetPREG(arg3, IORead16(&timestamp, (sign_16(arg1)+P_REG[arg2]) & 0xFFFFFFFE)); }
	    }
	    lastop = LASTOP_IN;
	END_OP_SKIPLO();


	// IN.W
	BEGIN_OP(IN_W);
	     v810_busy = 1;
	     V810_MISALIGN_CHK(sign_16(arg1)+P_REG[arg2], 4, "in.w");
	     if((sign_16(arg1)+P_REG[arg2]) & 3)	/* all ones, as in.h above (hwtest2 page 1) */
	     {
	      ADDCLOCK(3);
	      { SetPREG(arg3, 0xFFFFFFFF); }
	     }
	     else if(IORead32)
	     {
              ADDCLOCK(3);
              SetPREG(arg3, IORead32(&timestamp, (sign_16(arg1)+P_REG[arg2]) & 0xFFFFFFFC));
	     }
	     else
	     {
	      uint32 eff_addr = (sign_16(arg1) + P_REG[arg2]) & 0xFFFFFFFC;
	      uint32 rv;

	      ADDCLOCK(5);

	      rv = IORead16(&timestamp, eff_addr);
	      rv |= IORead16(&timestamp, eff_addr | 2) << 16;

              SetPREG(arg3, rv);
	     }
	     lastop = LASTOP_IN;
	END_OP_SKIPLO();


	// OUT.B
	BEGIN_OP(OUT_B);
	     v810_busy = 1;
             ADDCLOCK(1);
             IOWrite8(&timestamp, sign_16(arg2)+P_REG[arg3],P_REG[arg1]&0xFF);

	     if(lastop == LASTOP_OUT_B)
	     {
	      ADDCLOCK(1);
	     }
	     lastop = LASTOP_OUT_B;
	END_OP_SKIPLO();


	// OUT.H
	BEGIN_OP(OUT_H);
	     v810_busy = 1;
             ADDCLOCK(1);
             V810_MISALIGN_CHK(sign_16(arg2)+P_REG[arg3], 2, "out.h");
             IOWrite16(&timestamp, (sign_16(arg2)+P_REG[arg3])&0xFFFFFFFE,P_REG[arg1]&0xFFFF);

             if(lastop == LASTOP_OUT_H)
             {
              ADDCLOCK(1);
             }
	     lastop = LASTOP_OUT_H;
	END_OP_SKIPLO();


	// OUT.W
	BEGIN_OP(OUT_W);
	     v810_busy = 1;
             ADDCLOCK(1);

	     V810_MISALIGN_CHK(sign_16(arg2)+P_REG[arg3], 4, "out.w");
	     if(IOWrite32)
              IOWrite32(&timestamp, (sign_16(arg2)+P_REG[arg3])&0xFFFFFFFC,P_REG[arg1]);
	     else
	     {
	      uint32 eff_addr = (sign_16(arg2)+P_REG[arg3])&0xFFFFFFFC;
              IOWrite16(&timestamp, eff_addr, P_REG[arg1] & 0xFFFF);
              IOWrite16(&timestamp, eff_addr | 2, P_REG[arg1] >> 16);
	     }

             if(lastop == LASTOP_OUT_W)
             {
	      if(IOWrite32)
              {
	       ADDCLOCK(1);
	      }
	      else
	      {
	       ADDCLOCK(3);
	      }
             }
	     lastop = LASTOP_OUT_W;
	END_OP_SKIPLO();

	BEGIN_OP(NOP);
            (void)arg1;         // arg1 is unused.

            ADDCLOCK(1);
	    RB_INCPCBY2();
	END_OP();

	BEGIN_OP(RETI);
            (void)arg1;         // arg1 is unused.

            /* FE_game hwtest6 page 2 (console 2026-12-12): RETI loop 22.00 clk vs JMP loop 16.00 clk -> RETI = 9 clk (3 + 6). */
            ADDCLOCK(9);

            //Return from Trap/Interupt
            /* an interrupt's RETI, cache on, pays irq_post if the handler loaded or stored main RAM (see v810_fit_irq_post) */
            if(!(S_REG[PSW] & PSW_NP))
            {
             if((v810_irq_bits & 1) && (S_REG[CHCW] & 0x2) && v810_ram_data_n != v810_irq_ram_mark[0]) ADDCLOCK(v810_fit_irq_post);
             v810_irq_bits >>= 1;
             memmove(v810_irq_ram_mark, v810_irq_ram_mark + 1, 31 * sizeof(uint32));
            }
            if(S_REG[PSW] & PSW_NP) { // Read the FE Reg
                RB_SETPC(S_REG[FEPC] & 0xFFFFFFFE);
                S_REG[PSW] = S_REG[FEPSW];
            } else { 	//Read the EI Reg Interupt
                RB_SETPC(S_REG[EIPC] & 0xFFFFFFFE);
                S_REG[PSW] = S_REG[EIPSW];
            }
            if(!(S_REG[CHCW] & 0x2)) v810_unc_word = ~0u;
	    V810_RecalcIPendingCache();

            RB_ADDBT(old_PC, RB_GETPC(), 0);
	END_OP();

	BEGIN_OP(MUL);
	     v810_busy = 1;
             ADDCLOCK(13);

             uint64 temp = (int64)(int32)P_REG[arg1] * (int32)P_REG[arg2];

             SetPREG(30, (uint32)(temp >> 32));
             SetPREG(arg2, temp);
	     SetSZ(P_REG[arg2]);
	     SetFlag(PSW_OV, temp != (uint64)(int64)(int32)(uint32)temp);
	     lastop = -1;
	END_OP_SKIPLO();

	BEGIN_OP(MULU);
	     v810_busy = 1;
             ADDCLOCK(13);
             uint64 temp = (uint64)P_REG[arg1] * (uint64)P_REG[arg2];

             SetPREG(30, (uint32)(temp >> 32));
 	     SetPREG(arg2, (uint32)temp);

	     SetSZ(P_REG[arg2]);
	     SetFlag(PSW_OV, temp != (uint32)temp);
	     lastop = -1;
	END_OP_SKIPLO();

	BEGIN_OP(DIVU);
            /* FE_game hwtest6 page 10 (console 2026-12-12): DIVU is 37.0 clk for every non-zero operand pair (no early-out). */
            ADDCLOCK(37);
            v810_div_end = timestamp;
            if(P_REG[arg1] == 0) // Divide by zero!
	    {
	     RB_DECPCBY2();
	     Exception(ZERO_DIV_HANDLER_ADDR, ECODE_ZERO_DIV);
	     CHECK_HALTED();
            }
	    else
	    {
	     // Careful here, since arg2 can be == 30
	     uint32 quotient = (uint32)P_REG[arg2] / (uint32)P_REG[arg1];
	     uint32 remainder = (uint32)P_REG[arg2] % (uint32)P_REG[arg1];

	     SetPREG(30, remainder);
             SetPREG(arg2, quotient);

	     SetFlag(PSW_OV, FALSE);
	     SetSZ(quotient);
            }
	    lastop = -1;
	END_OP_SKIPLO();

	BEGIN_OP(DIV);
             //if(P_REG[arg1] & P_REG[arg2] & 0x80000000)
             //{
             // printf("Div: %08x %08x\n", P_REG[arg1], P_REG[arg2]);
             //}

            /* FE_game hwtest6 page 10 (console 2026-12-12): DIV takes 12.0 clk when divisor is +1 or -1
             * (7/1, 0/1, -7/1, 0x80000000/-1 all 12.0 clk), and 39 clk (38.9 measured) for all other divisors
             * regardless of dividend width (0x7FFF/3, 0xFFFF/3, 0x10000/3, 0x7FFFFFFF/3, -1/3, 1000000/1000). */
            ADDCLOCK((v810_fit_div_short && (P_REG[arg1] == 1u || P_REG[arg1] == 0xFFFFFFFFu)) ? 12 : 39);
            v810_div_end = timestamp;
            if((uint32)P_REG[arg1] == 0) // Divide by zero!
	    {
	     RB_DECPCBY2();
	     Exception(ZERO_DIV_HANDLER_ADDR, ECODE_ZERO_DIV);
	     CHECK_HALTED();
            }
	    else
	    {
                if((P_REG[arg2]==0x80000000)&&(P_REG[arg1]==0xFFFFFFFF))
		{
			SetFlag(PSW_OV, TRUE);
			P_REG[30]=0;
	                SetPREG(arg2, 0x80000000);
	                SetSZ(P_REG[arg2]);
		}
		else
		{
		     // Careful here, since arg2 can be == 30
        	     uint32 quotient = (int32)P_REG[arg2] / (int32)P_REG[arg1];
	             uint32 remainder = (int32)P_REG[arg2] % (int32)P_REG[arg1];

	             SetPREG(30, remainder);
	             SetPREG(arg2, quotient);

	             SetFlag(PSW_OV, FALSE);
	             SetSZ(quotient);
		}
	    }
	    lastop = -1;
	END_OP_SKIPLO();

	BEGIN_OP(FPP);
            ADDCLOCK(1);
	    /* FE_game hwtest4 Page 8 (b): 'mulf.s (0*0); bne' 13.9 clk, 'mulf.s; nop; bne' 14.0 clk (10 + 3 flag stall + 1). */
	    v810_flag_lat_fpp = arg3 == CMPF_S ? 7 : arg3 == MULF_S ? 3 : 2;
	    V810_fpu_subop(&timestamp, arg3, arg1, arg2);
	    lastop = -1;
	    CHECK_HALTED();
	END_OP_SKIPLO();

	BEGIN_OP(BSTR);
	    if(!in_bstr)
	    {
             ADDCLOCK(1);
	     /* The fixed start-up cost the per-word model below lacks: V810 manual tables 5-12 / 5-13 (32-bit bus) give
	      * 3N + 35 for an upward search, 26..43 for a downward one ending in its first word, 6N + 30..36 for the
	      * arithmetic ops; the per-word part (3 / about 12 clk from RAM) already matches the console.  Console: FE_game
	      * hwtest4 page 1 (b) (capture 2026-12-12, two runs, 15-clk timer): searches 45-75 clk, 150-bit logic ops
	      * 105-150 clk, against 15-30 and 75-90 without this; 1K-word MOVBSU 12.2 clk/word, SCH1BSU 3.1 (unchanged). */
	     if(arg2 < 0x4) ADDCLOCK(35)
	     else if(arg2 >= 0x8 && arg2 < 0x10) ADDCLOCK(30)
	    }

            if(V810_bstr_subop(&timestamp, arg2, arg1))
	    {
	     RB_DECPCBY2();
             in_bstr = TRUE;
             in_bstr_to = tmpop;
	    }
	    else
	    {
	     in_bstr = FALSE;
	     have_src_cache = have_dst_cache = FALSE;
	    }
	END_OP();

	BEGIN_OP(HALT);
            (void)arg1;         // arg1 is unused.

            ADDCLOCK(1);
	    Halted = HALT_HALT;
	    /* Stop here, not at the next event: the V810 manual (HALT, "Supplement") stores the instruction after HALT in EIPC when the
	     * interrupt that ends the halt is accepted, so nothing after HALT runs before it. Upstream Mednafen ran on until the next
	     * scheduled event (a timer read right after HALT came back 9 clk later; FE_game hwtest4 page 1 c, HALT row). */
	    CHECK_HALTED();
	END_OP();

	BEGIN_OP(TRAP);
            (void)arg2;         // arg2 is unused.

            ADDCLOCK(15);

            if(EmuTrapHandler && EmuTrapHandler(arg1 & 0x1F))
            {
             CHECK_HALTED();
            }
            else
            {
	     Exception(TRAP_HANDLER_BASE + (arg1 & 0x10), ECODE_TRAP_BASE + (arg1 & 0x1F));
	     CHECK_HALTED();
            }
	END_OP();

	BEGIN_OP(CAXI);
            //printf("Untested opcode: caxi\n");

	    // Lock bus(N/A)

            ADDCLOCK(20);	/* FE_game hwtest4 page 3 (console 2026-12-12): 'caxi 64[r20], r13; nop; bne' 22.2 clk, cache off 31.4 */

	    {
	     uint32 addr, tmp, compare_temp;
	     uint32 to_write;

             addr = sign_16(arg1) + P_REG[arg2];
	     addr &= ~3;

	     if(MemReadBus32[addr >> 24])
	      tmp = MemRead32(&timestamp, addr);
	     else
	     {
	      tmp = MemRead16(&timestamp, addr);
	      tmp |= MemRead16(&timestamp, addr | 2) << 16;
	     }

             compare_temp = P_REG[arg3] - tmp;

             SetSZ(compare_temp);
             SetFlag(PSW_OV, ((P_REG[arg3]^tmp)&(P_REG[arg3]^compare_temp))&0x80000000);
             SetFlag(PSW_CY, compare_temp > P_REG[arg3]);

	     if(!compare_temp) // If they're equal...
	      to_write = P_REG[30];
	     else
	      to_write = tmp;

	     if(MemWriteBus32[addr >> 24])
	      MemWrite32(&timestamp, addr, to_write);
	     else
	     {
              MemWrite16(&timestamp, addr, to_write & 0xFFFF);
              MemWrite16(&timestamp, addr | 2, to_write >> 16);
	     }
	     P_REG[arg3] = tmp;
	    }

	    // Unlock bus(N/A)

	END_OP();



	op_INT_HANDLER:
	{
	 int iNum = ilevel;

	 { static int trace_irq = -1; static unsigned long n_irq;
	   if(trace_irq < 0) trace_irq = (pcfx_env.irq_trace == 1);
	   if(trace_irq && V810_GetPC() < 0xFFF00000u && (n_irq++ < 60)) { extern unsigned short PCFXIRQ_Read16(unsigned int); fprintf(stderr, "[IRQ] level %d at pc %08x psw %08x ts %d asserted %04x mask %04x\n", iNum, V810_GetPC(), S_REG[PSW], (int)v810_timestamp, PCFXIRQ_Read16(0), PCFXIRQ_Read16(0x40)); } }

	 S_REG[EIPC]  = V810_GetPC();
	 S_REG[EIPSW] = S_REG[PSW];
	 { extern void PCFXIRQ_Accepted(int, uint32, int32); PCFXIRQ_Accepted(iNum, S_REG[EIPC], timestamp_rl); }

	 /* FE_game hwtest6 page 2 (console 2026-12-12): line-timer IRQ costs 39.6 clk warm (@0/@4/@8/@12/@16, entry 1.01 ticks),
	  * 436.4 clk cold (entry 5.12 ticks), 72.7 clk cache off (entry 3.03 ticks).  The entry latency applies both with cache
	  * on and off.  RETI's post-interrupt penalty applies only to a handler that touched RAM (v810_fit_irq_post): this one does not. */
	 timestamp_rl += V810_IRQ_ENTRY_CACHED;
	 if(!(S_REG[CHCW] & 0x2)) v810_unc_word = ~0u;
	 { extern uint32 KING_IRQEntryWait(int32); timestamp_rl += KING_IRQEntryWait(timestamp_rl); }	/* behind queued KRAM writes (king.c) */
	 v810_irq_bits = (v810_irq_bits << 1) | 1;
	 memmove(v810_irq_ram_mark + 1, v810_irq_ram_mark, 31 * sizeof(uint32)); v810_irq_ram_mark[0] = v810_ram_data_n;

	 V810_SetPC(0xFFFFFE00 | (iNum << 4));

	 RB_ADDBT(old_PC, RB_GETPC(), 0xFE00 | (iNum << 4));

	 S_REG[ECR] = 0xFE00 | (iNum << 4);

	 S_REG[PSW] |= PSW_EP;
	 S_REG[PSW] |= PSW_ID;
	 S_REG[PSW] &= ~PSW_AE;

	 // Now, set need to set the interrupt enable level to he level that is being processed + 1,
	 // saturating at 15.
	 iNum++;

	 if(iNum > 0x0F)
	  iNum = 0x0F;

	 S_REG[PSW] &= ~PSW_IA;
	 S_REG[PSW] |= iNum << 16;

	 // Accepting an interrupt takes us out of normal HALT status, of course!
	 Halted = HALT_NONE;

	 // Invalidate our bitstring state(forces the instruction to be re-read, and the r/w buffers reloaded).
	 in_bstr = FALSE;
	 have_src_cache = FALSE;
	 have_dst_cache = FALSE;

	 IPendingCache = 0;

 	 goto OpFinished;
	}


	BEGIN_OP(INVALID);
	    RB_DECPCBY2();
	    if(!RB_AccurateMode)
	    {
	     RB_SETPC(RB_GETPC());
	     if((uint32)(RB_RDOP(0, 0) >> 9) != opcode)
	     {
	      //printf("Trampoline: %08x %02x\n", RB_GETPC(), opcode >> 1);
	     }
	     else
	     {
              ADDCLOCK(1);
              Exception(INVALID_OP_HANDLER_ADDR, ECODE_INVALID_OP);
              CHECK_HALTED();
	     }
	    }
	    else
	    {
	     ADDCLOCK(1);
	     Exception(INVALID_OP_HANDLER_ADDR, ECODE_INVALID_OP);
             CHECK_HALTED();
	    }
	END_OP();

	}

	OpFinished:	;
	lastop = opcode;
	OpFinishedSkipLO: ;
	V810_FLAG_TRACK();	// record whether THIS instruction wrote PSW flags, for the next one
     }	// end  while(timestamp_rl < next_event_ts)
     next_event_ts = event_handler(timestamp_rl);
     //printf("Next: %d, Cur: %d\n", next_event_ts, timestamp);
    }

v810_timestamp = timestamp_rl;
