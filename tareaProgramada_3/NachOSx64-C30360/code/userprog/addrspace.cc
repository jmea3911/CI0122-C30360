// addrspace.cc 
//	Routines to manage address spaces (executing user programs).
//
//	In order to run a user program, you must:
//
//	1. link with the -N -T 0 option 
//	2. run coff2noff to convert the object file to Nachos format
//		(Nachos object code format is essentially just a simpler
//		version of the UNIX executable object code format)
//	3. load the NOFF file into the Nachos file system
//		(if you haven't implemented the file system yet, you
//		don't need to do this last step)
//
// Copyright (c) 1992-1993 The Regents of the University of California.
// All rights reserved.  See copyright.h for copyright notice and limitation 
// of liability and disclaimer of warranty provisions.
//
// Copyright (c) -2026 Universidad de Costa Rica

#include "copyright.h"
#include "system.h"
#include "addrspace.h"
#include "noff.h"
#include "bitmap.h"
#include "synch.h"


/*
 * ======================================================================
 * Proyecto 3: memoria virtual de NachOS (paginacion por demanda)
 * ======================================================================
 *
 * ESTRUCTURAS
 *  - pageTable (una por AddrSpace): se indexa por numero de pagina virtual
 *    (vpn). Cada entrada es un TranslationEntry: virtualPage, physicalPage,
 *    valid, readOnly, use y dirty. Con VM todas las entradas empiezan con
 *    valid = false: al crear el proceso no se carga ninguna pagina.
 *  - tlb (una sola, en Machine): TLBSize = 4 entradas, cada una de tipo
 *    TranslationEntry. Con USE_TLB, Machine::pageTable debe ser NULL y
 *    Translate solo mira la TLB. La TLB es una cache de la tabla de paginas:
 *    si la pagina no esta en la TLB hay un PageFaultException, aunque la
 *    pagina si este en memoria (en ese caso solo se copia la entrada).
 *    El hardware pone use y dirty en la entrada de la TLB, no en la
 *    tabla de paginas; por eso SyncTLB() las copia antes de decidir.
 *  - ipt (tabla de paginas invertida, un elemento por marco): quien usa el
 *    marco (AddrSpace) y que pagina virtual contiene. Se usa para elegir
 *    y desalojar victimas.
 *  - SWAP: archivo "SWAP" con SwapPages paginas (swapMap controla los
 *    espacios libres) y swapSlot[vpn] en cada AddrSpace con el espacio
 *    donde esta la copia de cada pagina (-1 si no tiene).
 *
 * TABLA DE CASOS DE UNA FALTA DE PAGINA (la pagina no esta en memoria)
 *
 *  Tipo de pagina      De donde entra            Puede estar sucia   Victima (si la desalojan)
 *  ------------------  ------------------------  ------------------  --------------------------------
 *  Texto (codigo)      ejecutable (segmento      No (solo se lee)    Se descarta; no va al SWAP. Si una
 *                      code)                                         pagina mezcla codigo y datos y
 *                                                                    esta sucia, si va al SWAP.
 *  Datos inicializados 1a vez: ejecutable        Si                  Va al SWAP.
 *                      Despues: SWAP
 *  Datos no            1a vez: ceros (bzero)     Si                  Va al SWAP.
 *  inicializados       Despues: SWAP
 *  Pila                1a vez: ceros (bzero)     Si                  Va al SWAP.
 *                      Despues: SWAP
 *
 *  En todos los casos, para que la excepcion no vuelva a ocurrir se
 *  actualizan: la tabla de paginas del dueno de la victima (valid = false),
 *  la TLB (se invalida la entrada de la victima), la ipt, y para la pagina
 *  que entra su entrada en la tabla de paginas (marco, valid = true,
 *  use = dirty = false) y una entrada de la TLB.
 *
 * FLUJO DE PageFault(vpn)  (bajo vmSem, el semaforo que protege todo esto)
 *  1. Se cuenta la excepcion. Si la pagina no esta valida en la tabla de
 *     paginas, se cuenta una falta de pagina real y se busca un marco:
 *     uno libre o la victima de Second Chance (GetFrame).
 *  2. Si la victima debe ir al SWAP, se escribe (Evict) y se actualizan
 *     sus estructuras. La pagina entrante se carga con LoadPage.
 *  3. Se instala la traduccion en la TLB (InstallTLB), tambien con Second
 *     Chance. La instruccion que fallo se vuelve a ejecutar (no se avanza
 *     el PC).
 *
 * REEMPLAZO (Second Chance, como pide el Read.Me)
 *  - Marcos: reloj sobre la ipt. Si la pagina tiene use = 1 se le pone 0 y
 *    se salta; si tiene use = 0 es la victima.
 *  - TLB: primero una entrada libre; si no, reloj sobre las entradas,
 *    guardando antes use/dirty de la entrada en la tabla de paginas.
 *  - Al cambiar de proceso (SaveState/RestoreState) se guardan use/dirty
 *    y se invalida toda la TLB, porque sus entradas son de un solo proceso.
 *
 * SWAP
 *  - Tamano: la regla general es 2 veces la memoria fisica (2 x 32 = 64
 *    paginas, el minimo que pide el Read.Me); se usan 256 para dar margen.
 *  - SWAP_EVICT_ALL = 1: toda pagina evictada que no sea de codigo se
 *    escribe al SWAP, este sucia o no. Con 0 solo se escriben las sucias.
 *    Con 1 se reproducen los contadores de escrituras del Read.Me
 *    (matmult20 = 46); con 0 da 40.
 *  - Las lecturas y escrituras al SWAP se cuentan en Disk I/O.
 *
 * LIMITACION: Fork no esta soportado junto con VM (los hilos de un mismo
 * proceso necesitarian compartir las paginas de codigo y datos).
 */

#ifdef VM
//----------------------------------------------------------------------
// Proyecto 3: estado global de la memoria virtual
//----------------------------------------------------------------------
#define SwapPages 256			// swap area (at least 64 pages)

// 1: every evicted page that is not (only) code is written to swap, even if
//    it is clean. 0: only dirty pages are written.
#define SWAP_EVICT_ALL 1

struct FrameInfo {			// inverted page table: one entry per frame
    AddrSpace *owner;			// NULL if the frame is free
    int vpn;				// virtual page held by the frame
};

static FrameInfo ipt[NumPhysPages];
static Semaphore *vmSem = NULL;		// mutual exclusion for the whole VM state
static BitMap *swapMap = NULL;		// free/used swap slots
static OpenFile *swapFile = NULL;
static bool vmReady = false;
static int clockHand = 0;		// second chance over the frames
static int tlbHand = 0;			// second chance over the TLB entries
static int maxSwapSlot = -1;		// highest swap slot ever used

static void
VMInit()
{
    if (vmReady)
        return;
    vmReady = true;
    vmSem = new Semaphore("VM mutex", 1);
    swapMap = new BitMap(SwapPages);
    for (int i = 0; i < NumPhysPages; i++) {
        ipt[i].owner = NULL;
        ipt[i].vpn = -1;
    }
    fileSystem->Remove("SWAP");
    fileSystem->Create("SWAP", SwapPages * PageSize);
    swapFile = fileSystem->Open("SWAP");
    ASSERT(swapFile != NULL);
}

// Copy the part of one segment that falls inside virtual page "vpn"
static void
CopySegment(OpenFile *f, int segVA, int segFile, int segSize, int vpn, char *dst)
{
    int pageStart = vpn * PageSize;
    int pageEnd = pageStart + PageSize;
    int segEnd = segVA + segSize;
    int from = (segVA > pageStart) ? segVA : pageStart;
    int to = (segEnd < pageEnd) ? segEnd : pageEnd;
    if (segSize > 0 && from < to)
        f->ReadAt(dst + (from - pageStart), to - from, segFile + (from - segVA));
}
#endif

//----------------------------------------------------------------------
// SwapHeader
// 	Do little endian to big endian conversion on the bytes in the 
//	object file header, in case the file was generated on a little
//	endian machine, and we're now running on a big endian machine.
//----------------------------------------------------------------------

static void 
SwapHeader (NoffHeader *noffH)
{
	noffH->noffMagic = WordToHost(noffH->noffMagic);
	noffH->code.size = WordToHost(noffH->code.size);
	noffH->code.virtualAddr = WordToHost(noffH->code.virtualAddr);
	noffH->code.inFileAddr = WordToHost(noffH->code.inFileAddr);
	noffH->initData.size = WordToHost(noffH->initData.size);
	noffH->initData.virtualAddr = WordToHost(noffH->initData.virtualAddr);
	noffH->initData.inFileAddr = WordToHost(noffH->initData.inFileAddr);
	noffH->uninitData.size = WordToHost(noffH->uninitData.size);
	noffH->uninitData.virtualAddr = WordToHost(noffH->uninitData.virtualAddr);
	noffH->uninitData.inFileAddr = WordToHost(noffH->uninitData.inFileAddr);
}

//----------------------------------------------------------------------
// AddrSpace::AddrSpace
// 	Create an address space to run a user program.
//	Load the program from a file "executable", and set everything
//	up so that we can start executing user instructions.
//
//	Assumes that the object code file is in NOFF format.
//
//	First, set up the translation from program memory to physical 
//	memory.  For now, this is really simple (1:1), since we are
//	only uniprogramming, and we have a single unsegmented page table
//
//	"executable" is the file containing the object code to load into memory
//----------------------------------------------------------------------

AddrSpace::AddrSpace(OpenFile *executable)
{
    NoffHeader noffH;
    unsigned int i, size;

    executable->ReadAt((char *)&noffH, sizeof(noffH), 0);
    if ((noffH.noffMagic != NOFFMAGIC) && 
		(WordToHost(noffH.noffMagic) == NOFFMAGIC))
    	SwapHeader(&noffH);
    ASSERT(noffH.noffMagic == NOFFMAGIC);

// how big is address space?
    size = noffH.code.size + noffH.initData.size + noffH.uninitData.size 
			+ UserStackSize;	// we need to increase the size
						// to leave room for the stack
    numPages = divRoundUp(size, PageSize);
    size = numPages * PageSize;

        DEBUG('a', "Initializing address space, num pages %d, size %d\n",
                    numPages, size);



#ifdef VM
    // Demand paging: nothing is loaded now, every page starts invalid
    VMInit();
    exeFile = executable;			// kept open; deleted in ~AddrSpace
    segVA[0] = noffH.code.virtualAddr;
    segFile[0] = noffH.code.inFileAddr;
    segSize[0] = noffH.code.size;
    segVA[1] = noffH.initData.virtualAddr;
    segFile[1] = noffH.initData.inFileAddr;
    segSize[1] = noffH.initData.size;

    pageTable = new TranslationEntry[numPages];
    swapSlot = new int[numPages];
    for (i = 0; i < numPages; i++) {
        pageTable[i].virtualPage = i;
        pageTable[i].physicalPage = 0;
        pageTable[i].valid = false;		// VM: every page starts invalid
        pageTable[i].use = false;
        pageTable[i].dirty = false;
        pageTable[i].readOnly = false;
        swapSlot[i] = -1;
    }
    sharedPages = numPages;			// unused with VM
    sharedUsers = new int;
    *sharedUsers = 1;
    return;
#endif

// check there are enough free frames, then take them (all under the mutex)
    machine->memoryMapSem->P();
    if (numPages > (unsigned int)machine->memoryMap->NumClear()) {
        machine->memoryMapSem->V();
        // code and data pages can be shared by Fork; the stack is always private
        
        printf("Not enough free frames: need %d, have %d\n", numPages,
                machine->memoryMap->NumClear());
        ASSERT(false);
    }

    this->pageTable = new TranslationEntry[numPages];
    for (i = 0; i < numPages; i++) {
        pageTable[i].virtualPage = i;
        pageTable[i].physicalPage = machine->memoryMap->Find();
        pageTable[i].valid = true;
        pageTable[i].use = false;
        pageTable[i].dirty = false;
        pageTable[i].readOnly = false;
        DEBUG('a', "Virtual page %d -> physical frame %d\n", i,
                pageTable[i].physicalPage);
    }
    machine->memoryMapSem->V();
    sharedPages = numPages - UserStackSize / PageSize;
    sharedUsers = new int;
    *sharedUsers = 1;

// zero out ONLY our own frames (uninitialized data and stack included)
    for (i = 0; i < numPages; i++)
        bzero(&(machine->mainMemory[pageTable[i].physicalPage * PageSize]),
                PageSize);

// then, copy in the code and data segments, page by page
    if (noffH.code.size > 0) {
        LoadSegment(executable, noffH.code.virtualAddr, noffH.code.size,
                    noffH.code.inFileAddr);
    }
    if (noffH.initData.size > 0) {
        LoadSegment(executable, noffH.initData.virtualAddr,
                    noffH.initData.size, noffH.initData.inFileAddr);
    }
}

bool
AddrSpace::Fits(OpenFile *executable)
{
    NoffHeader noffH;
    executable->ReadAt((char *)&noffH, sizeof(noffH), 0);
    if ((noffH.noffMagic != NOFFMAGIC) &&
		(WordToHost(noffH.noffMagic) == NOFFMAGIC))
    	SwapHeader(&noffH);
    if (noffH.noffMagic != NOFFMAGIC)
        return false;
    unsigned int size = noffH.code.size + noffH.initData.size +
                        noffH.uninitData.size + UserStackSize;
#ifdef VM
    // With demand paging the program does not need free frames, only swap
    VMInit();
    return divRoundUp(size, PageSize) <= (unsigned int)swapMap->NumClear();
#endif
    machine->memoryMapSem->P();
    bool ok = divRoundUp(size, PageSize) <= (unsigned int)machine->memoryMap->NumClear();
    machine->memoryMapSem->V();
    return ok;
}

AddrSpace::AddrSpace(AddrSpace *parent)
{
    unsigned int i;

#ifdef VM
    printf("Fork is not supported together with VM\n");
    ASSERT(false);
#endif

    numPages = parent->numPages;
    sharedPages = parent->sharedPages;
    sharedUsers = parent->sharedUsers;

    machine->memoryMapSem->P();
    if (numPages - sharedPages > (unsigned int)machine->memoryMap->NumClear()) {
        machine->memoryMapSem->V();
        printf("Not enough free frames for a new stack\n");
        ASSERT(false);
    }
    (*sharedUsers)++;

    this->pageTable = new TranslationEntry[numPages];
    for (i = 0; i < sharedPages; i++)
        pageTable[i] = parent->pageTable[i];		// shared frames
    for (i = sharedPages; i < numPages; i++) {		// private stack
        pageTable[i].virtualPage = i;
        pageTable[i].physicalPage = machine->memoryMap->Find();
        pageTable[i].valid = true;
        pageTable[i].use = false;
        pageTable[i].dirty = false;
        pageTable[i].readOnly = false;
        DEBUG('a', "Fork: stack page %d -> physical frame %d\n", i,
                pageTable[i].physicalPage);
    }
    machine->memoryMapSem->V();

    for (i = sharedPages; i < numPages; i++)
        bzero(&(machine->mainMemory[pageTable[i].physicalPage * PageSize]),
                PageSize);
}

void
AddrSpace::LoadSegment(OpenFile *executable, int virtualAddr, int size,
                       int inFileAddr)
{
    int done = 0;

    while (done < size) {
        int vaddr = virtualAddr + done;
        int vpage = vaddr / PageSize;
        int offset = vaddr % PageSize;
        int chunk = PageSize - offset;      // up to the end of this page
        if (chunk > size - done)
            chunk = size - done;            // last, partial chunk

        int physAddr = pageTable[vpage].physicalPage * PageSize + offset;
        executable->ReadAt(&(machine->mainMemory[physAddr]), chunk,
                           inFileAddr + done);
        done += chunk;
    }
}

//----------------------------------------------------------------------
// AddrSpace::~AddrSpace
// 	Dealloate an address space.  Nothing for now!
//----------------------------------------------------------------------

AddrSpace::~AddrSpace()
{
#ifdef VM
    // machine is NULL if NachOS is already cleaning up (see Cleanup).
    // No semaphore here: this runs from the scheduler, it must not block.
    if (machine != NULL) {
        for (unsigned int vpn = 0; vpn < numPages; vpn++) {
            if (pageTable[vpn].valid) {
                int f = pageTable[vpn].physicalPage;
                ipt[f].owner = NULL;
                machine->memoryMap->Clear(f);
                for (int t = 0; t < TLBSize; t++)	// stale TLB entries
                    if (machine->tlb[t].valid && machine->tlb[t].physicalPage == f)
                        machine->tlb[t].valid = false;
            }
            if (swapSlot[vpn] >= 0)
                swapMap->Clear(swapSlot[vpn]);
        }
    }
    delete [] swapSlot;
    delete exeFile;
    delete [] pageTable;
    delete sharedUsers;
    return;
#endif
    // machine is NULL if NachOS is already cleaning up (see Cleanup)
    if (machine != NULL) {
        machine->memoryMapSem->P();
        for (unsigned int i = sharedPages; i < numPages; i++)	// stack
            machine->memoryMap->Clear(pageTable[i].physicalPage);
        (*sharedUsers)--;
        if (*sharedUsers == 0) {		// last one: code and data too
            for (unsigned int i = 0; i < sharedPages; i++)
                machine->memoryMap->Clear(pageTable[i].physicalPage);
            delete sharedUsers;
        }
        DEBUG('a', "Address space freed, free frames now: %d\n",
                machine->memoryMap->NumClear());
        machine->memoryMapSem->V();
    }
    delete [] this->pageTable;
}

//----------------------------------------------------------------------
// AddrSpace::InitRegisters
// 	Set the initial values for the user-level register set.
//
// 	We write these directly into the "machine" registers, so
//	that we can immediately jump to user code.  Note that these
//	will be saved/restored into the currentThread->userRegisters
//	when this thread is context switched out.
//----------------------------------------------------------------------

void
AddrSpace::InitRegisters()
{
    int i;

    for (i = 0; i < NumTotalRegs; i++)
	machine->WriteRegister(i, 0);

    // Initial program counter -- must be location of "Start"
    machine->WriteRegister(PCReg, 0);	

    // Need to also tell MIPS where next instruction is, because
    // of branch delay possibility
    machine->WriteRegister(NextPCReg, 4);

   // Set the stack register to the end of the address space, where we
   // allocated the stack; but subtract off a bit, to make sure we don't
   // accidentally reference off the end!
    machine->WriteRegister(StackReg, numPages * PageSize - 16);
    DEBUG('a', "Initializing stack register to %d\n", numPages * PageSize - 16);
}

//----------------------------------------------------------------------
// AddrSpace::SaveState
// 	On a context switch, save any machine state, specific
//	to this address space, that needs saving.
//
//	For now, nothing!
//----------------------------------------------------------------------

void AddrSpace::SaveState() 
{
#ifdef VM
    // the TLB belongs to the running process: keep use/dirty, then empty it
    SyncTLB();
    InvalidateTLB();
#endif
}

//----------------------------------------------------------------------
// AddrSpace::RestoreState
// 	On a context switch, restore the machine state so that
//	this address space can run.
//
//      For now, tell the machine where to find the page table.
//----------------------------------------------------------------------

void AddrSpace::RestoreState() 
{
#ifdef VM
    // Translate uses the TLB only (pageTable must be NULL)
    InvalidateTLB();
    machine->pageTable = NULL;
    machine->pageTableSize = 0;
#else
    machine->pageTable = pageTable;
    machine->pageTableSize = numPages;
#endif
}

#ifdef VM
//----------------------------------------------------------------------
// Proyecto 3: page fault handling, TLB and SWAP
//----------------------------------------------------------------------

// Copy "use" and "dirty" of the TLB entries into the page table. The
// hardware only sets these bits in the TLB entry.
void
AddrSpace::SyncTLB()
{
    for (int i = 0; i < TLBSize; i++) {
        TranslationEntry *t = &machine->tlb[i];
        if (!t->valid)
            continue;
        unsigned int vpn = t->virtualPage;
        if (vpn < numPages && pageTable[vpn].valid
                && pageTable[vpn].physicalPage == t->physicalPage) {
            if (t->use)
                pageTable[vpn].use = true;
            if (t->dirty)
                pageTable[vpn].dirty = true;
        }
    }
}

void
AddrSpace::InvalidateTLB()
{
    for (int i = 0; i < TLBSize; i++)
        machine->tlb[i].valid = false;
}

// Put the translation of "vpn" in the TLB. Free entry first, otherwise
// second chance: entries with use = 1 get use = 0 and are skipped once.
void
AddrSpace::InstallTLB(int vpn)
{
    int slot = -1;
    for (int i = 0; i < TLBSize && slot < 0; i++)
        if (!machine->tlb[i].valid)
            slot = i;

    while (slot < 0) {
        int i = tlbHand;
        tlbHand = (tlbHand + 1) % TLBSize;
        TranslationEntry *t = &machine->tlb[i];
        // keep the information before touching the entry
        unsigned int old = t->virtualPage;
        if (old < numPages && pageTable[old].valid
                && pageTable[old].physicalPage == t->physicalPage) {
            if (t->use)
                pageTable[old].use = true;
            if (t->dirty)
                pageTable[old].dirty = true;
        }
        if (t->use)
            t->use = false;			// second chance
        else
            slot = i;				// victim
    }

    machine->tlb[slot] = pageTable[vpn];
    machine->tlb[slot].use = false;
}

// Fill "frame" with the contents of virtual page "vpn"
void
AddrSpace::LoadPage(int vpn, int frame)
{
    char *dst = &machine->mainMemory[frame * PageSize];
    bzero(dst, PageSize);			// uninitialized data and stack

    if (swapSlot[vpn] >= 0) {			// it was evicted dirty before
        swapFile->ReadAt(dst, PageSize, swapSlot[vpn] * PageSize);
        stats->numDiskReads++;
        return;
    }
    // first time: code and initialized data come from the executable
    for (int k = 0; k < 2; k++)
        CopySegment(exeFile, segVA[k], segFile[k], segSize[k], vpn, dst);
}

// Send the page held by "frame" to swap if it is dirty and free the frame
// for its new user. Clean pages are rebuilt from the executable (code,
// initialized data) or from zeros, or still have a valid copy in swap.
void
AddrSpace::Evict(int frame)
{
    AddrSpace *o = ipt[frame].owner;
    int vpn = ipt[frame].vpn;
    TranslationEntry *e = &o->pageTable[vpn];

    bool isCode = (vpn * PageSize < o->segVA[0] + o->segSize[0]);
    if (e->dirty || (SWAP_EVICT_ALL && !isCode)) {
        int slot = o->swapSlot[vpn];
        if (slot < 0) {
            slot = swapMap->Find();
            ASSERT(slot >= 0);			// swap full
            o->swapSlot[vpn] = slot;
            if (slot > maxSwapSlot)
                maxSwapSlot = slot;
        }
        swapFile->WriteAt(&machine->mainMemory[frame * PageSize], PageSize,
                          slot * PageSize);
        stats->numDiskWrites++;
    }
    e->valid = false;
    e->use = false;
    e->dirty = false;
    for (int i = 0; i < TLBSize; i++)		// the TLB must not keep it
        if (machine->tlb[i].valid && machine->tlb[i].physicalPage == frame)
            machine->tlb[i].valid = false;
    ipt[frame].owner = NULL;
}

// A free frame, or the victim chosen with second chance (clock) over the
// inverted page table. The caller already did SyncTLB().
int
AddrSpace::GetFrame()
{
    int f = machine->memoryMap->Find();
    if (f >= 0)
        return f;

    while (true) {
        f = clockHand;
        clockHand = (clockHand + 1) % NumPhysPages;
        ASSERT(ipt[f].owner != NULL);
        TranslationEntry *e = &ipt[f].owner->pageTable[ipt[f].vpn];
        if (e->use)
            e->use = false;			// second chance
        else {
            Evict(f);
            return f;				// the frame stays marked as used
        }
    }
}

// PageFaultException for virtual page "vpn": the page may be missing from
// memory (a real page fault) or only from the TLB.
void
AddrSpace::PageFault(int vpn)
{
    vmSem->P();
    stats->numPageExceptions++;
    if (vpn < 0 || vpn >= (int)numPages) {
        printf("Address error: virtual page %d is outside the address space\n", vpn);
        ASSERT(false);
    }

    if (!pageTable[vpn].valid) {
        stats->numPageFaults++;
        SyncTLB();
        int frame = GetFrame();
        LoadPage(vpn, frame);
        pageTable[vpn].physicalPage = frame;
        pageTable[vpn].valid = true;
        pageTable[vpn].use = false;
        pageTable[vpn].dirty = false;
        ipt[frame].owner = this;
        ipt[frame].vpn = vpn;
        DEBUG('v', "Page fault: page %d -> frame %d\n", vpn, frame);
    }
    InstallTLB(vpn);
    vmSem->V();
}

void
AddrSpace::VMCleanup()
{
    if (!vmReady)
        return;
    printf("Swap: highest position used %d\n", maxSwapSlot);
    delete swapFile;
    swapFile = NULL;
    fileSystem->Remove("SWAP");
}
#endif
