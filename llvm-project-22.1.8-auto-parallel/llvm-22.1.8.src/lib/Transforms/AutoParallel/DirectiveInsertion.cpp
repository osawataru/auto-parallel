#include "llvm/Transforms/DirectiveInsertion.h"

#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/CommandLine.h"
static cl::list<std::string> TargetFuncs("ditarget", cl::desc("Specify function to parralelize"), cl::CommaSeparated, cl::OneOrMore);
static cl::opt<bool> UseCounterBasedIndependence(
    "di-use-counter-independence",
    cl::desc("Resolve memory dependencies solely from GEP loop-counter use"),
    cl::init(false));

// A64Lifter preserves addresses in integer registers.  Consequently a fresh
// allocation commonly reaches a call as
//
//   call i64 @polybench_alloc_data(...)
//   inttoptr i64 %result to ptr
//
// and LLVM's ordinary underlying-object lookup cannot recover the allocation.
// Return a stable identity only for objects whose origin is safe to distinguish.
// The two wrappers below are part of the PolyBench runtime: every invocation
// obtains a new object through posix_memalign.  Unknown integer-returning calls
// deliberately remain unprovable.
static Value *getCallSiteObject(Value *V) {
  if (!V)
    return nullptr;

  V = V->stripPointerCasts();
  if (auto *I2P = dyn_cast<IntToPtrInst>(V))
    V = I2P->getOperand(0);

  while (auto *Cast = dyn_cast<CastInst>(V))
    V = Cast->getOperand(0);

  if (auto *CB = dyn_cast<CallBase>(V)) {
    Function *Callee = CB->getCalledFunction();
    if (!Callee)
      return nullptr;

    StringRef Name = Callee->getName();
    if (Name == "malloc" || Name == "calloc" || Name == "aligned_alloc" ||
        Name == "valloc" || Name == "xmalloc" ||
        Name == "polybench_alloc_data")
      return CB;

    return nullptr;
  }

  if (!V->getType()->isPointerTy())
    return nullptr;

  Value *Object = getUnderlyingObject(V);
  return isIdentifiedObject(Object) ? Object : nullptr;
}

// Prove that ArgNo is disjoint from every other pointer argument at every
// reachable direct call site.  Merely having different SSA values or different
// pointee types is not proof of no-aliasing, especially with opaque pointers.
static bool isNoAliasAtAllCallSites(Function &F, unsigned ArgNo) {
  bool SawCall = false;

  for (User *U : F.users()) {
    auto *CB = dyn_cast<CallBase>(U);
    if (!CB || CB->getCalledFunction() != &F)
      return false;

    Function *Caller = CB->getFunction();
    // An internal function with no users cannot be entered, so calls in the
    // lifter's unused indirect-call dispatcher do not constrain this proof.
    if (Caller && Caller->hasLocalLinkage() && Caller->use_empty())
      continue;

    if (ArgNo >= CB->arg_size())
      return false;

    Value *Object = getCallSiteObject(CB->getArgOperand(ArgNo));
    if (!Object)
      return false;

    SawCall = true;
    for (unsigned OtherNo = 0; OtherNo < F.arg_size(); ++OtherNo) {
      if (OtherNo == ArgNo || OtherNo >= CB->arg_size())
        continue;

      Argument *OtherArg = F.getArg(OtherNo);
      if (!OtherArg->getType()->isPointerTy())
        continue;

      Value *OtherObject = getCallSiteObject(CB->getArgOperand(OtherNo));
      if (!OtherObject || Object == OtherObject)
        return false;
    }
  }

  return SawCall;
}

static Value *getDependencyMemory(Value *V) {
  if (auto *SI = dyn_cast_or_null<StoreInst>(V))
    return SI->getPointerOperand();
  if (auto *LI = dyn_cast_or_null<LoadInst>(V))
    return LI->getPointerOperand();
  return V;
}

bool DirectiveInsertion::runOnModule(Module &M)
{    
	LLVMContext &TheContext = M.getContext();
	IRBuilder<> Builder(TheContext);
  errs()<<"[DirectiveInsertion] start\n";
  errs()<<"[DirectiveInsertion] Target Functions\n";
  for(auto &t: TargetFuncs)
    errs()<<t + "\n";
  errs()<<"\n";

  for(auto fitr = M.begin(); fitr != M.end(); ++fitr)
  {
    Function &F = *(fitr);
    // errs()<<"[DirectiveInsertion] [Function: "<<F.getName().str()<<"]\n";
    string funcName = F.getName().str();

    bool isFEmptyDeclaration = (F.empty() && F.isDeclaration());
    //bool isFuncTarget = std::find(std::begin(TargetFuncs), std::end(TargetFuncs), funcName) != std::end(TargetFuncs);
    bool isFuncTarget = true;
    for(std::string tf : TargetFuncs){
      isFuncTarget = funcName.find(tf)!=std::string::npos;
      if(!isFuncTarget)
        break;
    }
    if(isFEmptyDeclaration || !isFuncTarget){
      continue;
    }

    LI = &getAnalysis<LoopInfoWrapperPass>(F).getLoopInfo();
    if(LI->empty()){
      continue;
    }
    errs()<<"[DirectiveInsertion] [Function: "<<F.getName().str()<<"]\n";
    
    // Recover noalias from call sites.  The previous implementation inferred
    // it from the pointee type and only rejected literally identical operands.
    // That fails for lifted opaque-pointer IR and is not a sound alias proof.
    for(auto arg = F.arg_begin(); arg != F.arg_end(); arg++){
      if(!arg->getType()->isPointerTy())
        continue;

      errs()<<"[NA] checking arg: "<<*arg<<"\n";
      if(isNoAliasAtAllCallSites(F, arg->getArgNo())){
        errs()<<"[NA] Proven from allocation origins: "<<*arg<<"\n";
        arg->addAttr(Attribute::NoAlias);
      }else{
        errs()<<"[NA] Skip: distinct allocation origins are not proven at "
                "all call sites\n";
      }
    }

    /*
		//call private detect pass
    errs()<<"[DirectiveInsertion] call AllPrivateDetect\n";
    AllPrivateDetect *APD = &getAnalysis<AllPrivateDetect>(F);
    errs()<<"[DirectiveInsertion] check AllPrivateDetect\n";
    APD->startCheck();
    errs()<<"[DirectiveInsertion] end AllPrivateDetect\n";
    errs()<<"get AllPrivateDetect\n";
    if(APD != nullptr){
      AllPrivateMap = APD->getAllPrivate();
      PrivateMap = APD->getPrivate();
      LastPrivateMap = APD->getLastPrivate();
      FirstPrivateMap = APD->getFirstPrivate();
    }else{
      errs()<<"[DirectiveInsertion:EE] we can't get AllPrivateDetect class object\n";
      continue;
    }
		//debug
		errs()<<"[DirectiveInsertion]--- privatizable variables ---\n";
		for(auto mappair : AllPrivateMap){
			errs()<<"all: ";
			mappair.second->print(errs());
			errs()<<"\n";
		}
    //----------------
		for(auto mappair : PrivateMap){
			errs()<<"private: ";
			mappair.second->print(errs());
			errs()<<"\n";
		}
		for(auto mappair : LastPrivateMap){
			errs()<<"lastprivate: ";
		 	mappair.second->print(errs());
		 	errs()<<"\n";
		}
		for(auto mappair : FirstPrivateMap){
		 	errs()<<"firstprivate: ";
		 	mappair.second->print(errs());
		 	errs()<<"\n";
		}
		errs()<<"-------------------------------\n";
    */

		//call reduction detect pass
    ReductionDetect *RD = &getAnalysis<ReductionDetect>(F);
    RD->startCheck();
    errs()<<"get ReductionDetect\n";
    if(RD != nullptr){
      ReductionableMap = RD->getReductionable();
      UseAllCounterMap = RD->getUseAllCounterMap();  // 2024 added
      UsePartialCounterMap = RD->getUsePartialCounterMap();  // 2024 added
    }else{
      errs()<<"[DirectiveInsertion:EE] we can't get ReductionDetect class object\n";
      continue;
    }
		//debug
		errs()<<"[DirectiveInsertion]--- reductionable variables ---\n";
		for(auto mappair : ReductionableMap){
			errs()<<"reductionable elem: ";
			mappair.second->print(errs());
			errs()<<"\n";
		}
		errs()<<"[DirectiveInsertion]--- UseAllCounterMap ---\n";
		for(auto mappair : UseAllCounterMap){
      errs()<<mappair.first<<",  ";
      mappair.second->print(errs());
			errs()<<"\n";
		}
		errs()<<"[DirectiveInsertion]--- UsePartialCounterMap ---\n";
		for(auto mappair : UsePartialCounterMap){
      errs()<<mappair.first<<",  ";
      mappair.second.first->print(errs());
      errs()<<",  ";
      mappair.second.second->print(errs());
      errs()<<"\n";
		}
    



    //call DependencyCheck pass
    DependencyCheck *DC = &getAnalysis<DependencyCheck>(F);
    //check whether this loop is independent
    LI = &getAnalysis<LoopInfoWrapperPass>(F).getLoopInfo();
    // LoopInfo provide only for most outer loops
    for(auto litr = LI->begin(); litr != LI->end(); ++litr)//LoopInfo does not provide vector<Loop*>
    {
      Loop* L = *litr;
      checkRecursively(M,Builder,DC,L);
    }//end of liter
  } 
  return false;
}

// TODO
// 2024 added =========================================
Type* DirectiveInsertion::getArrayElemTy(Type* type){
  if(ArrayType* arrayType = dyn_cast<ArrayType>(type))
    return getArrayElemTy(arrayType->getElementType());
  else
    return type;
}

bool DirectiveInsertion::hasStructElemPointerTy(StructType* type){
  for(Type* elemTy : type->elements()){
    if(dyn_cast<PointerType>(elemTy))
      return true;
  }
  return false;
}

// コード全体で、argNo番目の引数と他の引数に同じ変数が渡されているか
bool DirectiveInsertion::hasSameAddr(Module &M, Function &checkF, unsigned argNo){
  for(Function &F : M)
    for(BasicBlock &BB : F)
      for(Instruction &I : BB)
        if(CallInst* CI = dyn_cast<CallInst>(&I))
          if(CI->getCalledFunction() == &checkF){
            //debug
            //errs()<<"[NA] "<<__func__<<": ";
            //CI->print(errs());
            //errs()<<"\n";

            Value* checkingOp = CI->getArgOperand(argNo);
            for(int aitr=0; aitr<(int)CI->arg_size(); aitr++){
              if((int)argNo == aitr)
                continue;

              Value* op = CI->getArgOperand(aitr);
              if(checkingOp == op){
                errs()<<"[NA] same addr: "<<checkingOp<<", "<<op<<"\n";
                return true;
              }
            }
          }
  return false;
}

void DirectiveInsertion::getValueUse(Value* V, Function &F, vector<Value*>* vec){
  // debug
  //errs()<<"[NA] "<<__func__<<": ";
  //V->print(errs());
  //errs()<<"\n";

  for(BasicBlock &BB : F)
    for(Instruction &I : BB){
      if(I.getOpcode()==Instruction::Store && I.getOperand(0) == V){
        vec->push_back(&I);
        getValueUse(I.getOperand(1), F, vec);
      }
      else
        for(Value* opeV : I.operands()){
          if(opeV == V){
            // debug
            //errs()<<"[@] NAVec insert: ";
            //I.print(errs());
            //errs()<<"\n";

            if(find(vec->begin(), vec->end(), &I) == vec->end()){
              vec->push_back(&I);
              getValueUse(&I, F, vec);
            }
          }
        }
    }
}

// =========================================

//if we don't check a loop's subloop, we can't detect 3 or more nested loop's dependency
void DirectiveInsertion::checkRecursively(Module &M, IRBuilder<> &Builder, DependencyCheck *DC,  Loop* L)
{
  CanDepMap = DC->getDependencyCandidate(L);
  insertDirective(M,Builder,DC,L);
  for(Loop* subL : *L){
    checkRecursively(M,Builder,DC,subL);
  }
}


//########################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################

void DirectiveInsertion::insertDirective(Module &M, IRBuilder<> &Builder, DependencyCheck *DC, Loop* L)
{
  /* LoopCounterMap
  first string: this inst's name
  second map: LoopExpr: first + "_init", "_incr", and "_cond" can be accessed
  */
  //debug
  for( auto pairptr : CanDepMap ){
    pairptr.second->print(errs());
    errs()<<"\n";
  }
  //---- end of dependency check ----

  //check whether the dependency is resolve-able
  bool loopIsIndependent = true;
  for( auto mappair : CanDepMap ){
    string depName = mappair.first;
    Instruction* depI = dyn_cast<Instruction>(mappair.second);
    //if the dependency is recorded in AllPrivateMap, it can be resolved
    if(AllPrivateMap.find(depName) != AllPrivateMap.end()){
      errs()<<"[DirectiveInsertion] privatizable: ";
    }
    //if the dependency is recorded in ReductionableMap, it can be resolved
    else if(auto RedIt = ReductionableMap.find(depName);
            RedIt != ReductionableMap.end() &&
            getDependencyMemory(RedIt->second) ==
                getDependencyMemory(mappair.second)){
      errs()<<"[DirectiveInsertion] reductionable: ";
    }
    // TODO
    // 2024 added =========================
    else if(UseCounterBasedIndependence &&
            UseAllCounterMap.find(depName) != UseAllCounterMap.end()){
      errs()<<"[DirectiveInsertion] use all counter: ";
    }
    else if(UseCounterBasedIndependence &&
            UsePartialCounterMap.find(depName) != UsePartialCounterMap.end()){
      auto itr = UsePartialCounterMap.find(depName);
      MapMap LCMap = DC->getLoopCounterMap(L);
      //debug
      //errs()<<"[DI] --------LCMap---------";
      //for(auto mappair : LCMap){
      //  errs()<<mappair.first;
      //  errs()<<"\n";
      //  for(auto elempair : mappair.second){
      //    errs()<<"elem: "<<elempair.first;
      //    elempair.second->print(errs());
      //    errs()<<"\n";
      //  }
      //  errs()<<"\n";
      //}
      //errs()<<"[DI] ------------------\n";

      Value* LCInit = nullptr;
      for(auto mappair : LCMap)
        for(auto elempair : mappair.second)
          LCInit = elempair.second;

      if(itr->second.second == LCInit){
        errs()<<"[DirectiveInsertion] use part counter, this loop is outermost in used counter: ";
      }
      else{
        errs()<<"[DirectiveInsertion] use part counter, this loop is \"not\" outermost in used counter (this loop is not parallelized): ";
        loopIsIndependent = false;
      }
    }
    // =========================
    //if the dependency exists out of this loop, it does not affect to the loop.
    else if( depI != nullptr && LI->getLoopDepth(depI->getParent()) < L->getLoopDepth()){
      errs()<<"[DirectiveInsertion] Outer dependency (it does not affect to this loop): ";
    }
    else{
      errs()<<"[DirectiveInsertion] Unsolved dependency: ";
      loopIsIndependent = false;
    }
    errs()<< depName << ": ";
    mappair.second->print(errs());
    errs()<<"\n";
  }
  //create directive for independent loop
  if( loopIsIndependent )
  {
    BasicBlock* BB = L->getHeader();// *(L->block_begin());
    insert_llvm_directive_decl(M,Builder);
    Builder.SetInsertPoint( BB->getFirstNonPHI() );
    errs()<<"[DirectiveInsertion] ######### Directive inserted #########\n";
    create_llvm_directive_call(M,Builder,L);
    errs()<<"##################\n";
  }
}

//########################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################


void DirectiveInsertion::insert_llvm_directive_decl(Module &M, IRBuilder<> &Builder)
{
	vector<Type*> ArgTys;
	LLVMContext &TheContext = M.getContext();
	//create MetadataAsValue for using as directive's Arg

	//get Metadata Type, and push it to ArgTys's back
	string str = "temporary MD";
	MDString* MDStr = MDString::get(TheContext, str.c_str());
	if( Metadata* MD = dyn_cast<Metadata>(MDStr) )
	{
		//MetadataAsValue is what we actually want
		//So other thing is not needed
		MetadataAsValue* MAV = MetadataAsValue::get(TheContext,MD);
		//Only MetadataAsValue can use getType method
		ArgTys.push_back(MAV->getType());
	}

	//create intrinsic func
	ArrayRef<Type*> ArgsRef(ArgTys);
	FunctionType* directiveTy =
		FunctionType::get(Builder.getVoidTy(), ArgsRef, false);
	M.getOrInsertFunction("llvm.directive", directiveTy);
}
void DirectiveInsertion::create_llvm_directive_call(Module &M, IRBuilder<> &Builder,  Loop *L)
{
	LLVMContext &TheContext = M.getContext();
	vector<Metadata*> MDVec;
	Function* F = M.getFunction("llvm.directive");

	//create directive's arguments
	vector<Value*> Args;
  {
    string pragmaStr = "#pragma omp parallel for";
    MDString* MDStr = MDString::get(TheContext, pragmaStr.c_str());
    if( Metadata* MD = dyn_cast<Metadata>(MDStr) ){
      MDVec.push_back( MD );
    }else{
      errs()<<"[llvm-pass:EE] Sorry MDStr was not casted to MD\n";
    }
  }
  string clauseStr;
  //create private clause
  clauseStr = getPrivateClause("private", PrivateMap, L);
  if( !clauseStr.empty() ){
    MDString* MDStr = MDString::get(TheContext, clauseStr.c_str());
    if( Metadata* MD = dyn_cast<Metadata>(MDStr) ){
      MDVec.push_back( MD );
    }else{
      errs()<<"[llvm-pass:EE] Sorry MDStr was not casted to MD\n";
    }
  }
  //create lastprivate clause
  clauseStr = getPrivateClause("lastprivate", LastPrivateMap, L);
  if( !clauseStr.empty() ){
    MDString* MDStr = MDString::get(TheContext, clauseStr.c_str());
    if( Metadata* MD = dyn_cast<Metadata>(MDStr) ){
      MDVec.push_back( MD );
    }else{
      errs()<<"[llvm-pass:EE] Sorry MDStr was not casted to MD\n";
    }
  }
  //create firstprivate clause
  clauseStr = getPrivateClause("firstprivate", FirstPrivateMap, L);
  if( !clauseStr.empty() ){
    MDString* MDStr = MDString::get(TheContext, clauseStr.c_str());
    if( Metadata* MD = dyn_cast<Metadata>(MDStr) ){
      MDVec.push_back( MD );
    }else{
      errs()<<"[llvm-pass:EE] Sorry MDStr was not casted to MD\n";
    }
  }
  //create reduction clause
  clauseStr = getReductionClause(L);
  if( !clauseStr.empty() ){
    MDString* MDStr = MDString::get(TheContext, clauseStr.c_str());
    if( Metadata* MD = dyn_cast<Metadata>(MDStr) ){
      MDVec.push_back( MD );
    }else{
      errs()<<"[llvm-pass:EE] Sorry MDStr was not casted to MD\n";
    }
  }

  //debug
  for(auto argMeta : MDVec){
    errs()<<"directive arg: ";
    argMeta->print(errs());
    errs()<<"\n";
  }

	//set directive's arguments (using MetadataAsValue)
	ArrayRef<Metadata*> MDs(MDVec);
	MDTuple* MDT = MDNode::get(TheContext,MDs);
	if( Metadata* MD = dyn_cast<Metadata>( MDT ) ){
		MetadataAsValue* MAV = MetadataAsValue::get(TheContext,MD);
		if(dyn_cast<Value>(MAV)){
			Args.push_back(MAV);
		}else{
			errs()<<"[llvm-pass:EE] Sorry MetadataAsValue was not casted to Value\n";
		}        
	}

	//loop argment set
	ArrayRef<Value*> ArgsRef(Args);
	Builder.CreateCall(
		/*FunctionType* FTy*/ F->getFunctionType(),
		/*Value* Callee*/ dyn_cast<Value>(F),
		/*ArrayRef<Value* > Args*/ ArgsRef
		);
}


//########################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################

string DirectiveInsertion::getPrivateClause(string clauseStr,
                                            ValMap checkingMap, Loop *L)
{
  vector<string> PrivateNames;
  for(auto mappair : checkingMap){
    Value *priV = mappair.second;
    if(Instruction *priI = dyn_cast<Instruction>(priV)){
      if(L->contains(priI) &&
         LI->getLoopDepth(priI->getParent()) == L->getLoopDepth())
        PrivateNames.push_back(mappair.first);
    }
  }
  string resultStr;
  if( !PrivateNames.empty() ){
    resultStr = clauseStr + "(";
    for(auto priStr : PrivateNames){
      resultStr += priStr + ",";
    }
    resultStr.pop_back();
    resultStr += ")";
  }
  return resultStr;
}


string DirectiveInsertion::getReductionClause(Loop *L)
{
  vector<string> ReductionNames;
  for(auto mappair : ReductionableMap){
    Value* redV = mappair.second;
    if( Instruction* redI = dyn_cast<Instruction>(redV) ){
      if( L->contains(redI) && 
          LI->getLoopDepth(redI->getParent()) == L->getLoopDepth() 
      ){
        ReductionNames.push_back(mappair.first);
      }
    }
  }
  string resultStr;
  if( !ReductionNames.empty() ){
    resultStr = "reduction(+:";
    for(auto priStr : ReductionNames){
      resultStr += priStr + ",";
    }
    resultStr.pop_back();
    resultStr += ")";
  }
  return resultStr;
}


//########################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################################


