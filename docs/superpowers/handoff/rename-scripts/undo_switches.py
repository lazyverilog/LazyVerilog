"""mut8.py: put a switch M(n) into both sources, build a tests binary in $S/mut8 beside the real one. Prints places that no longer match."""
import os,subprocess,sys,re
S=os.environ["S"]; R=os.getcwd().replace("\\","/"); D=S+"/mut8"; os.makedirs(D,exist_ok=True)
H='''#include <cstdlib>
#include <cstring>
static bool M(const char* n) { static const char* e = std::getenv("MUT"); return e && std::strcmp(e, n) == 0; }
'''
A=[("chain","const auto& loc = unseen_member ?","const auto& loc = unseen_member && !M(\"chain\") ?"),
("click","return use == DefinitionUse::Click ? in_file.best","return use == DefinitionUse::Click || M(\"click\") ? in_file.best"),
("argitem","(dot.dot || (use.kind == DefinitionTargetKind::Generic &&\n                         class_has","((dot.dot && !M(\"argitem\")) || (use.kind == DefinitionTargetKind::Generic && !M(\"inherit\") &&\n                         class_has"),
("argfield","            dot.dot && !dot.receiver)\n            return Meaning::Other;","            dot.dot && !dot.receiver && !M(\"argfield\"))\n            return Meaning::Other;"),
("argopen","                if (dot.dot && !dot.receiver)\n                    return std::nullopt;","                if (dot.dot && !dot.receiver && !M(\"argopen\"))\n                    return std::nullopt;"),
("alias",'if (!id->starts_with("name:"))','if (!id->starts_with("name:") || M("alias"))'),
("verify","            if (this_file_only)\n                return true;\n            auto actual","            if (this_file_only || M(\"verify\"))\n                return true;\n            auto actual"),
("INCR","                if (base_class_lookup_name(owner) != use.scope_class)\n                    return","                if (base_class_lookup_name(owner) != use.scope_class && !M(\"INCR\"))\n                    return"),
("outside","            outside_any_package(*def) &&\n            (imports","            outside_any_package(*def) && !M(\"outside\") &&\n            (imports"),
("typeparam","? type_parameter_receiver(doc, use, at.first) ?","? type_parameter_receiver(doc, use, at.first) && !M(\"typeparam\") ?"),
("callfield","            (member || after_dot(doc, at))) {\n            auto end","            (member || after_dot(doc, at)) && !M(\"callfield\")) {\n            auto end"),
("labels","            if (labels_coverage(doc.text,","            if (!M(\"labels\") && labels_coverage(doc.text,"),
("foreach","                const auto& locals = objects_named(doc, target->name);\n                if (","                const auto& locals = objects_named(doc, target->name);\n                if (!M(\"foreach\") && "),
("body","if (class_target && !method_target && !use.body_class.empty())","if (class_target && !method_target && !use.body_class.empty() && !M(\"body\"))"),
("clocking","return signal && is_target(*signal) ? Meaning::Target : Meaning::Other;\n        }\n        if","return signal && is_target(*signal) && !M(\"clocking\") ? Meaning::Target : Meaning::Other;\n        }\n        if"),
("through","                if (!through.empty())\n                    return through","                if (!through.empty() && !M(\"through\"))\n                    return through"),
("foreign","        if (foreign_receiver(doc, use, at.first))","        if (!M(\"foreign\") && foreign_receiver(doc, use, at.first))"),
("covergroup","                                  ? declares_covergroup(doc.text, path.front())","                                  ? !M(\"covergroup\") && declares_covergroup(doc.text, path.front())"),
("covergroup2","                                                    return declares_covergroup(","                                                    return !M(\"covergroup2\") && declares_covergroup("),
("placeholder","if (first.kind == slang::parsing::TokenKind::Placeholder)","if (first.kind == slang::parsing::TokenKind::Placeholder && !M(\"placeholder\"))"),
("implements","interface_class_declares(view, iface, member)","!M(\"implements\") && interface_class_declares(view, iface, member)"),
("disabled","if (in_disabled_text(*doc,","if (!M(\"disabled\") && in_disabled_text(*doc,"),
("macrowrites","if (macro_may_write(macro, target->name, qualifier_may_mean_target))","if (!M(\"macrowrites\") && macro_may_write(macro, target->name, qualifier_may_mean_target))"),
("retry","        if (!changed)\n            return locations;","        if (!changed || M(\"retry\"))\n            return locations;"),
("named","for (const auto& [at, object] : named_objects(*doc, file, target->name)) {","for (const auto& [at, object] : named_objects(*doc, file, target->name)) {\n                    if (M(\"named\")) continue;"),
("unread","                    unread_macro_calls[file].insert(macro_calls.begin(), macro_calls.end());","                    if (!M(\"unread\")) unread_macro_calls[file].insert(macro_calls.begin(), macro_calls.end());"),
("startvif","        if (!of_clocking && !strictly(","        if (!M(\"startvif\") && !of_clocking && !strictly("),
("local","const bool local = is_local_variable(","const bool local = !M(\"local\") && is_local_variable("),
("ascalls","                    if (call_queries && identifier_tokens_at(*as_calls->tree, file, {at}).front()) {\n                        meaning = meaning_of(*as_calls, *call_queries, at);\n","                    if (call_queries && identifier_tokens_at(*as_calls->tree, file, {at}).front()) {\n                        meaning = meaning_of(*as_calls, *call_queries, at);\n                        if (M(\"ascalls\") && meaning == Meaning::Unresolved) meaning = Meaning::Unknown;\n"),
("halves","    if (this_file_only || (rename_refusal && !rename_refusal->empty()))\n        return result;","    if (this_file_only || M(\"halves\") || (rename_refusal && !rename_refusal->empty()))\n        return result;"),
("nohalf","        if (rename_refusal)\n            *rename_refusal = \"cannot tell where the","        if (rename_refusal && !M(\"nohalf\"))\n            *rename_refusal = \"cannot tell where the"),
("otherfile","    if (others.empty() && !own->class_name.empty()) {","    if (others.empty() && !own->class_name.empty() && !M(\"otherfile\")) {"),
("argcursor","    if (!this_file_only)\n        if (const auto def =\n                named_argument","    if (!this_file_only && !M(\"argcursor\"))\n        if (const auto def =\n                named_argument"),
("argmeaning","        if (target_subroutine && dot.dot && !dot.receiver)","        if (target_subroutine && dot.dot && !dot.receiver && !M(\"argmeaning\"))"),
("argscan","                        if (dot.dot && !dot.receiver)\n                            open_questions","                        if (dot.dot && !dot.receiver && !M(\"argscan\"))\n                            open_questions"),
("argdot","        if (target_subroutine && dot.receiver)","        if (target_subroutine && dot.receiver && !M(\"argdot\"))"),
("ifport",'                              std::string_view("module_port::"),\n                              std::string_view("interface_subroutine::")}) {','                              std::string_view(M("ifport") ? "none::" : "module_port::"),\n                              std::string_view("interface_subroutine::")}) {'),
("cgargs",'            look(node.portList, node.name, "new");','            if (!M("cgargs")) look(node.portList, node.name, "new");'),
("callback",'if (rename && method_target && !unknown_use)\n                        for (const auto tick','if (rename && method_target && !unknown_use && !M("callback"))\n                        for (const auto tick'),
("callback2",'if (const auto inner = starts_macro_argument(body, tick, offset);\n                    inner &&','if (const auto inner = starts_macro_argument(body, tick, offset);\n                    !M("callback2") && inner &&'),
("ownbody",'            return (!declaration.in_subroutine &&','            return ((!declaration.in_subroutine || M("ownbody")) &&'),
("enumsig",'return foreign_receiver(doc, use, at.first) ? Meaning::Other : Meaning::Unknown;','return !M("enumsig") && foreign_receiver(doc, use, at.first) ? Meaning::Other : Meaning::Unknown;'),
("sublines",'                const auto lines = local || target_subroutine\n','                const auto lines = (local || target_subroutine) && !M("sublines")\n'),
("dotcomment",'    at = skip_blanks_and_comments_back(text, at);\n    if (at == 0 ||','    if (!M("dotcomment")) at = skip_blanks_and_comments_back(text, at); else while (at > 0 && std::isspace((unsigned char)text[at-1])) --at;\n    if (at == 0 ||'),
("macrounres","                    !(meaning == Meaning::Unresolved && !target_package.empty() && !class_target))\n                    continue;","                    !(meaning == Meaning::Unresolved && !target_package.empty() && !class_target && !M(\"macrounres\")))\n                    continue;"),
]
B=[("ixarg","            if (after_dot && !current_class.empty()) {","            if (after_dot && !current_class.empty() && !M(\"ixarg\")) {"),
("ixmember","            if (!after_dot && !of_class) {","            if (!after_dot && (!of_class || M(\"ixmember\"))) {"),
("ixcomment","            const size_t i = skip_blanks_and_comments_back(source, written.offset());","            size_t i = skip_blanks_and_comments_back(source, written.offset());\n            if (M(\"ixcomment\")) { i = std::min<size_t>(written.offset(), source.size()); while (i > 0 && std::isspace((unsigned char)source[i-1])) --i; }"),
("ixgroup","            const bool previously_in_subroutine = std::exchange(in_subroutine_, true);","            if (M(\"ixgroup\")) { visitDefault(node); return; }\n            const bool previously_in_subroutine = std::exchange(in_subroutine_, true);"),
("ixcall","                if (class_declares_member(name))\n                    return std::nullopt;","                if (!M(\"ixcall\") && class_declares_member(name))\n                    return std::nullopt;")]
names=[]
q=subprocess.run(["ninja","-C","build","-t","commands","lazyverilog-tests.exe"],capture_output=True,text=True).stdout.strip().split("\n")[-1]; CC=re.search(r"\S+clang\+\+\.exe",q)[0].replace("\\","/")
def patch(f,L):
    t=open(f,encoding="utf-8",newline="").read().replace("\r\n","\n")
    for n,a,b in L:
        if t.count(a)!=1: print("NOT APPLIED",n,t.count(a)); continue
        t=t.replace(a,b); names.append(n)
        for x in re.findall(r'M\("(\w+)"\)',b):
            if x not in names: names.append(x)
    return H+t
procs=[]
for f,L in (("src/analyzer.cpp",A),("src/syntax_index_shared.cpp",B)):
    b=os.path.basename(f); open(f"{D}/{b}","w",encoding="utf-8",newline="").write(patch(f,L))
    obj=f"CMakeFiles/lazyverilog-core.dir/{f}.obj"
    c=subprocess.run(["ninja","-C","build","-t","commands",obj],capture_output=True,text=True).stdout.strip().split("\n")[-1]
    c=c[c.index(".exe ")+5:]; c=re.sub(r" -MD .*","",c).replace("-O3","-O1").replace('\\"','@Q@').replace("\\","/").replace("@Q@",'\\"')
    open(f"{D}/{b}.rsp","w").write(f"{c} -I{R}/src -I{R}/src/features -c {D}/{b} -o {D}/{b}.o")
    procs.append((b,subprocess.Popen([os.environ["PY"],S+"/guard.py","1",CC,f"@{D}/{b}.rsp"],cwd="build",stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)))
for b,p in procs:
    o=p.communicate()[0]
    if p.returncode: print(b,o[-1500:])
subprocess.run([sys.executable,S+"/relink.py"," ".join(f"{D}/{b}.o" for b,_ in procs),D+"/t.exe"])
open(D+"/names","w").write("\n".join(names)); print(len(names),"switches")
