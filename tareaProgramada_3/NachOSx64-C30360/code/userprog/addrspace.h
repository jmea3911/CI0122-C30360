// addrspace.h 
//	Data structures to keep track of executing user programs 
//	(address spaces).
//
//	Each address space keeps its page table. With VM defined (Proyecto 3)
//	it also keeps the executable open and one swap slot per virtual page,
//	so pages are loaded on demand (see the comment block in addrspace.cc).
//	The user level CPU state is saved and restored in the thread
//	executing the user program (see thread.h).
//
// Copyright (c) 1992-1993 The Regents of the University of California.
// All rights reserved.  See copyright.h for copyright notice and limitation 
// of liability and disclaimer of warranty provisions.
//
// Copyright (c) -2026 Universidad de Costa Rica

#ifndef ADDRSPACE_H
#define ADDRSPACE_H

#include "copyright.h"
#include "filesys.h"

#define UserStackSize		1280 	// increase this as necessary!

class AddrSpace {
  public:
    AddrSpace(OpenFile *executable);	// Create an address space,
					// initializing it with the program
					// stored in the file "executable"
    ~AddrSpace();			// De-allocate an address space

    AddrSpace(AddrSpace *parent);

    static bool Fits(OpenFile *executable);	// enough free frames?

    void InitRegisters();		// Initialize user-level CPU registers,
					// before jumping to user code

    void SaveState();			// Save/restore address space-specific
    void RestoreState();		// info on a context switch 

  private:

    void LoadSegment(OpenFile *executable, int virtualAddr, int size,
    int inFileAddr);  
    TranslationEntry *pageTable;	// Assume linear page table translation
					// for now!
    unsigned int sharedPages;		// Pages of code and data (not stack)
    int *sharedUsers;			// How many address spaces share them
    unsigned int numPages;		// Number of pages in the virtual 
					// address space

#ifdef VM
  public:
    // Proyecto 3: memoria virtual por demanda, TLB y SWAP
    void PageFault(int vpn);		// resolve a PageFaultException
    static void VMCleanup();		// print swap stats, remove the swap file

  private:
    OpenFile *exeFile;			// executable, kept open to load pages on demand
    int segVA[2], segFile[2], segSize[2];	// code (0) and initData (1)
    int *swapSlot;			// per virtual page: swap slot, -1 if none

    void SyncTLB();			// copy use/dirty of the TLB entries to pageTable
    void InvalidateTLB();
    void InstallTLB(int vpn);		// second chance replacement in the TLB
    void LoadPage(int vpn, int frame);	// from swap, executable or zeros
    static int GetFrame();		// free frame or second chance victim
    static void Evict(int frame);
#endif
};

#endif // ADDRSPACE_H
