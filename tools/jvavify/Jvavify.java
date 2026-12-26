import com.sun.source.tree.*;
import com.sun.source.util.JavacTask;
import com.sun.source.util.TreePath;
import com.sun.source.util.TreeScanner;
import com.sun.source.util.TreePathScanner;
import com.sun.source.util.Trees;

import javax.lang.model.element.*;
import javax.lang.model.type.ArrayType;
import javax.lang.model.type.DeclaredType;
import javax.lang.model.type.ExecutableType;
import javax.lang.model.type.TypeKind;
import javax.lang.model.type.TypeVariable;
import javax.lang.model.type.WildcardType;
import javax.lang.model.util.Elements;
import javax.lang.model.util.Types;
import javax.lang.model.type.TypeMirror;
import javax.tools.*;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;
import java.util.stream.Collectors;

import static javax.lang.model.element.Modifier.*;

/** Source launcher for a deliberately small, typed subset of Java. */
public final class Jvavify {
    public static void main(String[] args) {
        try {
            String classpath = null;
            boolean external = false;
            boolean externalDfu = false;
            String usage = "Usage: java Jvavify.java <file.java|directory> --output <directory> [--classpath <path>] [--external] [--external-dfu]";
            if (args.length < 3 || !args[1].equals("--output")) throw new IllegalArgumentException(usage);
            for (int i = 3; i < args.length; i++) {
                if (args[i].equals("--external") && !external) external = true;
                else if (args[i].equals("--external-dfu") && !externalDfu) externalDfu = true;
                else if (args[i].equals("--classpath") && classpath == null && i + 1 < args.length) classpath = args[++i];
                else throw new IllegalArgumentException(usage);
            }
            translate(Path.of(args[0]), Path.of(args[2]), classpath, external || externalDfu, externalDfu);
        } catch (IOException | IllegalArgumentException ex) {
            System.err.println("jvavify: " + ex.getMessage());
            System.exit(1);
        }
    }

    private static void translate(Path input, Path output, String classpath, boolean external, boolean externalDfu) throws IOException {
        List<Path> files;
        try (var paths = Files.walk(input)) {
            files = paths.filter(p -> Files.isRegularFile(p) && p.toString().endsWith(".java")).sorted().toList();
        }
        if (files.isEmpty()) throw new IllegalArgumentException("No Java sources found in " + input);
        var compiler = ToolProvider.getSystemJavaCompiler();
        if (compiler == null) throw new IllegalArgumentException("A full JDK is required");
        var diagnostics = new DiagnosticCollector<JavaFileObject>();
        var generated = new LinkedHashMap<Path, String>();
        try (var manager = compiler.getStandardFileManager(diagnostics, Locale.ROOT, StandardCharsets.UTF_8)) {
            var options = new ArrayList<>(List.of("-proc:none", "-implicit:none", "-sourcepath", ""));
            if (classpath != null) options.addAll(List.of("-classpath", classpath));
            var task = (JavacTask) compiler.getTask(null, manager, diagnostics, options, null, manager.getJavaFileObjectsFromPaths(files));
            var units = new ArrayList<CompilationUnitTree>();
            task.parse().forEach(units::add);
            task.analyze();
            var errors = diagnostics.getDiagnostics().stream().filter(d -> d.getKind() == Diagnostic.Kind.ERROR).map(Object::toString).collect(Collectors.joining("\n"));
            if (!errors.isEmpty()) throw new IllegalArgumentException(errors);

            var trees = Trees.instance(task);
            var types = new HashSet<Element>();
            var packages = new HashSet<String>();
            for (var unit : units) {
                packages.add(Objects.toString(unit.getPackageName(), ""));
                for (var decl : unit.getTypeDecls()) {
                    if (decl instanceof ClassTree) types.add(trees.getElement(TreePath.getPath(unit, decl)));
                }
            }
            boolean multiPackage = packages.size() > 1;
            var bounds = classBounds(types);
            var nullable = Nullability.analyze(trees, units);
            var exceptions = new ExceptionCodes(trees, units, task.getElements());
            var projections = new Projections(trees, units);
            int entries = 0;
            var metadataDeclared = new HashSet<String>();
            var constraintsDeclared = new HashSet<String>();
            var orderingDeclared = new HashSet<String>();
            var arrayErrorsDeclared = new HashSet<String>();
            var streamErrorsDeclared = new HashSet<String>();
            var dependencies = new TreeSet<String>();
            boolean cleanup = false;
            boolean dfu = false;
            boolean netty = false;
            var adapters = new TreeSet<String>();
            for (var unit : units) {
                var emitter = new Emitter(unit, task, types, bounds, multiPackage, external, nullable, exceptions, projections, externalDfu);
                String name = Path.of(unit.getSourceFile().toUri()).getFileName().toString().replaceFirst("\\.java$", ".jvav");
                Path dest = output.resolve(emitter.namespace.replace('.', '/')).resolve(name);
                String source = emitter.render();
                cleanup |= emitter.needsCleanup;
                dfu |= emitter.needsDfu;
                netty |= emitter.needsNetty;
                adapters.addAll(emitter.adapters);
                if (emitter.metadata && metadataDeclared.add(emitter.namespace)) {
                    source += "\n[repeatable]\nannotation struct j_java_annotation(val name: string, val source: string)\n";
                }
                if (emitter.needsConversion && constraintsDeclared.add(emitter.namespace)) {
                    source += "\nfun j_accept<T>(value: T) {}\nconcept j_convertible<F, T>(value: F) = requires { j_accept<T>(value) }\n";
                }
                if (emitter.needsOrdering && orderingDeclared.add(emitter.namespace))
                    source += "\nconcept j_ordered<A, B>(a: A, b: B) = requires { a < b } || requires { a.compareTo(b): int }\n";
                if (emitter.needsArrayError && arrayErrorsDeclared.add(emitter.namespace))
                    source += "\nenum j_array_error { negative_length }\n";
                if (emitter.needsStreamError && streamErrorsDeclared.add(emitter.namespace))
                    source += "\nenum j_stream_error { negative_count }\n";
                if (!emitter.dependencies.isEmpty()) {
                    source = "// Requires external Jvav bindings listed in external.tsv\n" + source;
                    for (String dependency : emitter.dependencies)
                        dependencies.add(output.relativize(dest) + "\t" + dependency);
                }
                stage(generated, dest, source);
                if (emitter.entry != null) {
                    if (++entries > 1) throw emitter.error(emitter.entry, "Multiple main methods");
                    if (!emitter.namespace.isEmpty())
                        stage(generated, output.resolve("j_entry.jvav"), "import " + emitter.namespace + "\n\n" + emitter.entryPoint());
                }
            }
            var source = Path.of(System.getProperty("jdk.launcher.sourcefile", "tools/jvavify/Jvavify.java"));
            for (var adapter : adapters)
                stage(generated, output.resolve(adapter), Files.readString(source.resolveSibling(adapter)));
            if (dfu) stage(generated, output.resolve("j_dfu.jvav"), Files.readString(source.resolveSibling("j_dfu.jvav")));
            if (netty) stage(generated, output.resolve("j_netty.jvav"), Files.readString(source.resolveSibling("j_netty.jvav")));
            if (cleanup) stage(generated, output.resolve("j_cleanup.jvav"), CLEANUP);
            if (!exceptions.codes.isEmpty()) stage(generated, output.resolve("j_java_errors.jvav"), exceptions.render());
            if (!dependencies.isEmpty())
                stage(generated, output.resolve("external.tsv"), "file\tjava_type\tjvav_type\tmember\n" + String.join("\n", dependencies) + "\n");
        }
        // Finish analysis of all packages before publishing any source.
        for (var file : generated.entrySet()) {
            Files.createDirectories(file.getKey().toAbsolutePath().getParent());
            Files.writeString(file.getKey(), file.getValue(), StandardOpenOption.CREATE_NEW);
            System.out.println(file.getKey());
        }
    }

    private static void stage(Map<Path, String> generated, Path dest, String source) {
        if (generated.putIfAbsent(dest, source) != null || Files.exists(dest, LinkOption.NOFOLLOW_LINKS))
            throw new IllegalArgumentException("Refusing to overwrite " + dest);
    }

    // Jvav constraints use interfaces. Generate a nominal marker only for a
    // class actually used as an upper bound, shared by all its subclasses.
    private static Set<TypeElement> classBounds(Set<Element> types) {
        var bounds = new HashSet<TypeElement>();
        var pending = new ArrayDeque<>(types);
        while (!pending.isEmpty()) {
            var element = pending.removeFirst();
            if (element instanceof TypeElement cls) pending.addAll(cls.getEnclosedElements());
            if (!(element instanceof Parameterizable declaration)) continue;
            for (var parameter : declaration.getTypeParameters()) {
                for (var bound : parameter.getBounds()) {
                    if (bound instanceof DeclaredType t && t.asElement() instanceof TypeElement base && base.getKind() == ElementKind.CLASS)
                        bounds.add(base);
                }
            }
        }
        return bounds;
    }

    private static boolean nullFallback(MethodInvocationTree call) {
        return call.getMethodSelect() instanceof MemberSelectTree select && select.getIdentifier().contentEquals("orElse")
            && call.getArguments().size() == 1 && call.getArguments().getFirst().getKind() == Tree.Kind.NULL_LITERAL;
    }

    // Follow assignments between declarations, including calls across files.
    // Nullable elements of a container and nullable containers are distinct.
    private static final class Nullability extends TreePathScanner<Void, Void> {
        private final Trees trees;
        private final Set<Element> nullable = new HashSet<>();
        private final Map<ExecutableElement, Boolean> sourceMethods = new HashMap<>();

        private boolean sourceMethod(ExecutableElement method) {
            return sourceMethods.computeIfAbsent(method, m -> trees.getTree(m) != null);
        }
        private final Map<Element, Set<Element>> flows = new HashMap<>();

        private Nullability(Trees trees) { this.trees = trees; }

        static Set<Element> analyze(Trees trees, List<CompilationUnitTree> units) {
            var scan = new Nullability(trees);
            for (var unit : units) scan.scan(unit, null);
            var pending = new ArrayDeque<>(scan.nullable);
            while (!pending.isEmpty()) {
                for (var next : scan.flows.getOrDefault(pending.removeFirst(), Set.of()))
                    if (scan.nullable.add(next)) pending.addLast(next);
            }
            return scan.nullable;
        }

        private Element symbol(Tree child) {
            return trees.getElement(new TreePath(getCurrentPath(), child));
        }

        private boolean reference(Element e) {
            if (e == null) return false;
            if (e instanceof ExecutableElement method)
                return method.getKind() == ElementKind.METHOD && !method.getReturnType().getKind().isPrimitive()
                    && method.getReturnType().getKind() != TypeKind.VOID;
            return e instanceof VariableElement && !e.asType().getKind().isPrimitive() && e.getKind() != ElementKind.ENUM_CONSTANT;
        }

        private void connect(Element target, ExpressionTree value) {
            if (value == null || !reference(target)) return;
            switch (value) {
                case LiteralTree literal when literal.getValue() == null -> nullable.add(target);
                case ParenthesizedTree group -> connect(target, group.getExpression());
                case ConditionalExpressionTree branch -> {
                    connect(target, branch.getTrueExpression());
                    connect(target, branch.getFalseExpression());
                }
                case IdentifierTree id when id.getName().contentEquals("this") || id.getName().contentEquals("super") -> {}
                case IdentifierTree _, MemberSelectTree _, MethodInvocationTree _ -> {
                    var source = symbol(value);
                    if (value instanceof MethodInvocationTree call && source instanceof ExecutableElement method) {
                        if (Emitter.nullablePlatform(method)) nullable.add(target);
                        if (nullFallback(call) && method.getEnclosingElement().toString().equals("java.util.Optional")) nullable.add(target);
                        if (call.getMethodSelect() instanceof MemberSelectTree select && select.getIdentifier().contentEquals("get")) {
                            var receiver = trees.getTypeMirror(new TreePath(getCurrentPath(), select.getExpression()));
                            if (Set.of("hash_map", "map").contains(Emitter.collection(receiver))) nullable.add(target);
                        }
                        if (!sourceMethod(method)) return;
                    }
                    if (reference(source)) flows.computeIfAbsent(source, k -> new HashSet<>()).add(target);
                }
                default -> {}
            }
        }

        private void annotation(Element declaration, ModifiersTree modifiers) {
            if (!reference(declaration)) return;
            for (var annotation : modifiers.getAnnotations()) {
                String name = annotation.getAnnotationType().toString();
                if (name.equals("Nullable") || name.endsWith(".Nullable")) nullable.add(declaration);
            }
        }

        @Override public Void visitMethod(MethodTree tree, Void unused) {
            annotation(trees.getElement(getCurrentPath()), tree.getModifiers());
            return super.visitMethod(tree, unused);
        }

        @Override public Void visitVariable(VariableTree tree, Void unused) {
            var variable = trees.getElement(getCurrentPath());
            annotation(variable, tree.getModifiers());
            if (reference(variable) && variable.getKind() == ElementKind.FIELD && tree.getInitializer() == null && !variable.getModifiers().contains(FINAL))
                nullable.add(variable);
            connect(variable, tree.getInitializer());
            return super.visitVariable(tree, unused);
        }

        @Override public Void visitAssignment(AssignmentTree tree, Void unused) {
            connect(symbol(tree.getVariable()), tree.getExpression());
            return super.visitAssignment(tree, unused);
        }

        @Override public Void visitReturn(ReturnTree tree, Void unused) {
            for (var path = getCurrentPath().getParentPath(); path != null; path = path.getParentPath()) {
                if (path.getLeaf() instanceof LambdaExpressionTree) break;
                if (path.getLeaf() instanceof MethodTree) {
                    connect(trees.getElement(path), tree.getExpression());
                    break;
                }
            }
            return super.visitReturn(tree, unused);
        }

        private void nullableSelector(ExpressionTree subject, List<? extends CaseTree> cases) {
            if (cases.stream().flatMap(c -> c.getLabels().stream()).noneMatch(label ->
                label instanceof ConstantCaseLabelTree c && c.getConstantExpression().getKind() == Tree.Kind.NULL_LITERAL)) return;
            while (subject instanceof ParenthesizedTree group) subject = group.getExpression();
            var source = symbol(subject);
            if (reference(source) && (!(source instanceof ExecutableElement m) || sourceMethod(m))) nullable.add(source);
        }

        @Override public Void visitSwitch(SwitchTree tree, Void unused) {
            nullableSelector(tree.getExpression(), tree.getCases());
            return super.visitSwitch(tree, unused);
        }

        @Override public Void visitSwitchExpression(SwitchExpressionTree tree, Void unused) {
            nullableSelector(tree.getExpression(), tree.getCases());
            return super.visitSwitchExpression(tree, unused);
        }

        @Override public Void visitBinary(BinaryTree tree, Void unused) {
            if (tree.getKind() == Tree.Kind.EQUAL_TO || tree.getKind() == Tree.Kind.NOT_EQUAL_TO) {
                var other = tree.getLeftOperand().getKind() == Tree.Kind.NULL_LITERAL ? tree.getRightOperand()
                    : tree.getRightOperand().getKind() == Tree.Kind.NULL_LITERAL ? tree.getLeftOperand() : null;
                if (other != null) {
                    var e = symbol(other);
                    if (reference(e) && (!(e instanceof ExecutableElement m) || sourceMethod(m))) nullable.add(e);
                }
            }
            return super.visitBinary(tree, unused);
        }

        private void arguments(List<? extends ExpressionTree> arguments) {
            if (!(trees.getElement(getCurrentPath()) instanceof ExecutableElement method) || !sourceMethod(method)) return;
            int n = method.getParameters().size() - (method.isVarArgs() ? 1 : 0);
            for (int i = 0; i < n && i < arguments.size(); i++) connect(method.getParameters().get(i), arguments.get(i));
        }

        @Override public Void visitMethodInvocation(MethodInvocationTree tree, Void unused) {
            arguments(tree.getArguments());
            return super.visitMethodInvocation(tree, unused);
        }

        @Override public Void visitNewClass(NewClassTree tree, Void unused) {
            arguments(tree.getArguments());
            return super.visitNewClass(tree, unused);
        }
    }

    // A single enumeration preserves exception identity across packages. The
    // handlers expand subclasses in Java source order, including multi-catch.
    private static final class ExceptionCodes extends TreePathScanner<Void, Void> {
        private final Trees trees;
        private final Map<String, TypeElement> codes = new TreeMap<>();

        private final Elements elements;
        private final Set<TypeElement> enumLookups = new HashSet<>();

        ExceptionCodes(Trees trees, List<CompilationUnitTree> units, Elements elements) {
            this.elements = elements;
            this.trees = trees;
            for (var unit : units) scan(unit, null);
        }

        static String code(TypeElement cls) {
            return cls.getQualifiedName().toString().replace("_", "_u").replace(".", "_");
        }

        static boolean supported(TypeElement cls) {
            String name = cls.getQualifiedName().toString();
            return name.startsWith("java.") && name.matches("[a-zA-Z0-9_.]+");
        }

        private void register(TypeMirror type) {
            if (type instanceof javax.lang.model.type.UnionType union) union.getAlternatives().forEach(this::register);
            if (type instanceof DeclaredType declared && declared.asElement() instanceof TypeElement cls && supported(cls))
                codes.put(code(cls), cls);
        }

        private void registerEnumLookup() {
            if (trees.getElement(getCurrentPath()) instanceof ExecutableElement method && generatedEnumMethod(method)
                && method.getSimpleName().contentEquals("valueOf") && enumLookups.add((TypeElement) method.getEnclosingElement())) {
                register(elements.getTypeElement("java.lang.IllegalArgumentException").asType());
                register(elements.getTypeElement("java.lang.NullPointerException").asType());
            }
        }

        @Override public Void visitMemberReference(MemberReferenceTree tree, Void unused) {
            if (tree.getName().contentEquals("valueOf")) registerEnumLookup();
            return super.visitMemberReference(tree, unused);
        }

        @Override public Void visitMethodInvocation(MethodInvocationTree tree, Void unused) {
            if (tree.getMethodSelect() instanceof MemberSelectTree s && s.getIdentifier().contentEquals("valueOf")
                || tree.getMethodSelect() instanceof IdentifierTree i && i.getName().contentEquals("valueOf")) registerEnumLookup();
            if (tree.getMethodSelect() instanceof MemberSelectTree select && select.getIdentifier().contentEquals("orElseThrow")
                && tree.getArguments().size() == 1) {
                var argument = tree.getArguments().getFirst();
                if (argument instanceof LambdaExpressionTree lambda && lambda.getBody() instanceof NewClassTree creation)
                    register(trees.getTypeMirror(new TreePath(getCurrentPath(), creation)));
                if (argument instanceof MemberReferenceTree ref && ref.getMode() == MemberReferenceTree.ReferenceMode.NEW)
                    register(trees.getTypeMirror(new TreePath(getCurrentPath(), ref.getQualifierExpression())));
            }
            return super.visitMethodInvocation(tree, unused);
        }

        @Override public Void visitThrow(ThrowTree tree, Void unused) {
            if (tree.getExpression() instanceof NewClassTree creation)
                register(trees.getTypeMirror(new TreePath(getCurrentPath(), creation)));
            return super.visitThrow(tree, unused);
        }

        @Override public Void visitCatch(CatchTree tree, Void unused) {
            var variable = trees.getElement(new TreePath(getCurrentPath(), tree.getParameter()));
            register(variable.asType());
            return super.visitCatch(tree, unused);
        }

        String render() {
            return "namespace j_java_errors\n\nenum code {\n    " + String.join(",\n    ", codes.keySet()) + "\n}\n";
        }
    }

    // Record the shapes before emitting any package. Type arguments vary by
    // use site, but a declaration needs only one interface for each shape.
    private static final class Projections extends TreePathScanner<Void, Void> {
        private final Trees trees;
        private final Map<Element, Set<String>> shapes = new HashMap<>();
        private final Set<Element> queriedClasses = new HashSet<>();

        @Override public Void visitMethodInvocation(MethodInvocationTree call, Void unused) {
            boolean classQuery = switch (call.getMethodSelect()) {
                case MemberSelectTree member -> member.getIdentifier().contentEquals("getClass");
                case IdentifierTree id -> id.getName().contentEquals("getClass");
                default -> false;
            };
            if (classQuery && call.getArguments().isEmpty()
                && trees.getElement(getCurrentPath()) instanceof ExecutableElement method && method.getSimpleName().contentEquals("getClass")
                && method.getEnclosingElement().toString().equals("java.lang.Object")) {
                if (call.getMethodSelect() instanceof MemberSelectTree access) {
                    var receiver = new TreePath(new TreePath(getCurrentPath(), access), access.getExpression());
                    if (trees.getTypeMirror(receiver) instanceof DeclaredType type) queriedClasses.add(type.asElement());
                } else {
                    for (var path = getCurrentPath(); path != null; path = path.getParentPath()) {
                        if (path.getLeaf() instanceof ClassTree) {
                            queriedClasses.add(trees.getElement(path));
                            break;
                        }
                    }
                }
            }
            return super.visitMethodInvocation(call, unused);
        }

        // A base-typed call must dispatch to the actual translated subclass.
        boolean needsClassToken(TypeElement cls) {
            for (var current = cls; current != null && !current.getQualifiedName().contentEquals("java.lang.Object");) {
                if (queriedClasses.contains(current)) return true;
                current = current.getSuperclass() instanceof DeclaredType parent ? (TypeElement) parent.asElement() : null;
            }
            return false;
        }

        Projections(Trees trees, List<CompilationUnitTree> units) {
            this.trees = trees;
            for (var unit : units) scan(unit, null);
        }

        static String shape(DeclaredType type) {
            var shape = new StringBuilder();
            for (var argument : type.getTypeArguments()) {
                if (argument instanceof WildcardType wildcard)
                    shape.append(wildcard.getSuperBound() != null ? 'i' : wildcard.getExtendsBound() != null ? 'o' : 'u');
                else shape.append('v');
            }
            return shape.toString();
        }

        @Override public Void visitParameterizedType(ParameterizedTypeTree tree, Void unused) {
            if (tree.getTypeArguments().stream().anyMatch(t -> t instanceof WildcardTree)
                && trees.getTypeMirror(getCurrentPath()) instanceof DeclaredType declared)
                shapes.computeIfAbsent(declared.asElement(), key -> new TreeSet<>()).add(shape(declared));
            return super.visitParameterizedType(tree, unused);
        }

        Set<String> of(TypeElement cls) {
            return Emitter.inner(cls) ? Set.of() : shapes.getOrDefault(cls, Set.of());
        }
    }

    private static final String CLEANUP = """
        namespace j_cleanup

        interface closeable {
            fun close()
        }

        enum transfer { returning, breaking, continuing }
        enum failure { native_error }

        // finish propagates close errors on normal exits. While an exception
        // is active the destructor preserves the primary failure instead.
        class resource<T>(private val item: T?) {
            private mut var active: bool = true
            fun finish() {
                if (!this.active) return
                this.active = false
                if (this.item.has_value) this.item!!.close()
            }
            ~resource() { try? this.finish() }
        }
        """;

    private static boolean closeable(Element cls) {
        return cls instanceof TypeElement type && (type.getQualifiedName().contentEquals("java.lang.AutoCloseable")
            || type.getQualifiedName().contentEquals("java.io.Closeable"));
    }

    private static boolean generatedEnumMethod(ExecutableElement method) {
        if (method.getEnclosingElement().getKind() != ElementKind.ENUM || !method.getModifiers().contains(STATIC)) return false;
        var params = method.getParameters();
        return method.getSimpleName().contentEquals("values") && params.isEmpty()
            || method.getSimpleName().contentEquals("valueOf") && params.size() == 1 && params.getFirst().asType().toString().equals("java.lang.String");
    }

    private static final class Emitter {
        private static final Set<String> MATH = Set.of("min", "max", "abs", "expm1", "log1p", "sqrt", "cbrt", "hypot", "floor", "ceil", "exp", "log", "log10", "sin", "cos", "tan", "asin", "acos", "atan", "atan2", "sinh", "cosh", "tanh", "fma");
        private static final Set<String> RESERVED = Set.of("fun", "val", "var", "mut", "ref", "view", "move", "struct", "namespace", "unsafe", "async", "await", "yield", "match", "when", "in", "as", "is", "operator", "using", "discard", "concept", "where", "pure", "noalloc", "constexpr", "consteval", "inline", "string", "bool", "usize", "int64", "int16", "int8", "char16", "extern", "isolated", "noreturn", "noexcept", "nodiscard", "forceinline", "object");
        private final CompilationUnitTree unit;
        private final Trees trees;
        private final Elements elements;
        private final Types mirrors;
        private final Map<TypeElement, Boolean> plainEnums = new HashMap<>();
        private final Set<Element> types;
        private final Set<TypeElement> bounds;
        private final boolean external;
        private final boolean externalDfu;
        private final ExceptionCodes exceptions;
        private final Projections projections;
        private final Set<Element> nullable;
        private final Set<String> dependencies = new TreeSet<>();
        private final String namespace;
        private final Map<Tree, TreePath> paths = new IdentityHashMap<>();
        private final Set<String> imports = new TreeSet<>();
        private final Set<String> concepts = new LinkedHashSet<>();
        private final StringBuilder body = new StringBuilder();
        private int depth;
        private MethodTree entry;
        private Element argsParameter;
        private TypeElement owner;
        private boolean metadata;
        private boolean needsCleanup;
        private boolean needsConversion;
        private boolean needsOrdering;
        private boolean needsArrayError;
        private boolean needsStreamError;
        private String privateAccess = "private ";
        private boolean needsDfu;
        private boolean needsNetty;
        private final Set<String> adapters = new TreeSet<>();
        private record Anonymous(String name, TypeElement outer, List<TypeParameterElement> parameters, Map<Element, String> captures, List<String> fields, List<String> baseArguments) {}
        private final Map<TypeElement, Anonymous> anonymous = new LinkedHashMap<>();
        private final Map<TypeElement, String> lifted = new LinkedHashMap<>();
        private final Set<Element> reassigned = new HashSet<>();
        private final Set<Element> copiedParameters = new HashSet<>();
        private final Set<Element> delayed = new HashSet<>();
        private Set<String> nest = Set.of();

        Emitter(CompilationUnitTree unit, JavacTask task, Set<Element> types, Set<TypeElement> bounds, boolean multiPackage, boolean external, Set<Element> nullable, ExceptionCodes exceptions, Projections projections, boolean externalDfu) {
            this.externalDfu = externalDfu;
            this.projections = projections;
            this.exceptions = exceptions;
            this.nullable = nullable;
            this.external = external;
            this.unit = unit;
            this.trees = Trees.instance(task);
            this.elements = task.getElements();
            this.mirrors = task.getTypes();
            this.types = types;
            this.bounds = bounds;
            new TreeScanner<Void, TreePath>() {
                @Override public Void scan(Tree node, TreePath parent) {
                    if (node == null) return null;
                    var path = parent == null ? new TreePath(unit) : new TreePath(parent, node);
                    paths.put(node, path);
                    super.scan(node, path);
                    if (node instanceof NewClassTree creation && creation.getClassBody() != null && symbol(creation) instanceof ExecutableElement constructor
                        && constructor.getEnclosingElement() instanceof TypeElement cls && cls.getNestingKind() == NestingKind.ANONYMOUS) {
                        TypeElement root = cls;
                        for (Element e = cls; e != null; e = e.getEnclosingElement()) if (e instanceof TypeElement t) root = t;
                        String id = "j_anonymous_" + root.getSimpleName().toString().replace("_", "_u").replace("$", "_d") + "_" + trees.getSourcePositions().getStartPosition(creation);
                        anonymous.put(cls, new Anonymous(id, null, new ArrayList<>(), new LinkedHashMap<>(), new ArrayList<>(), new ArrayList<>()));
                    }
                    // Look up the actual declaration after visiting the target.
                    // Mutating a parameter's field or array element is not a rebind.
                    ExpressionTree target = switch (node) {
                        case AssignmentTree assign -> assign.getVariable();
                        case CompoundAssignmentTree assign -> assign.getVariable();
                        case UnaryTree update -> switch (node.getKind()) {
                            case POSTFIX_INCREMENT, POSTFIX_DECREMENT, PREFIX_INCREMENT, PREFIX_DECREMENT -> update.getExpression();
                            default -> null;
                        };
                        default -> null;
                    };
                    if (target != null && ungroup(target) instanceof IdentifierTree id && symbol(id) instanceof VariableElement variable)
                        reassigned.add(variable);
                    return null;
                }
            }.scan(unit, null);
            namespace = multiPackage ? namespaceName(unit, Objects.toString(unit.getPackageName(), "")) : "";
        }

        IllegalArgumentException error(Tree site, String message) {
            long offset = trees.getSourcePositions().getStartPosition(site);
            var lines = unit.getLineMap();
            return new IllegalArgumentException(unit.getSourceFile().getName() + ":" + lines.getLineNumber(offset) + ":" + lines.getColumnNumber(offset) + ": " + message);
        }

        private Element symbol(Tree tree) { return trees.getElement(paths.get(tree)); }
        private TypeMirror type(Tree tree) { return trees.getTypeMirror(paths.get(tree)); }
        private void line(String text) { body.append("    ".repeat(depth)).append(text).append('\n'); }

        private String name(Tree site, Name id) {
            return identifier(site, id.toString());
        }

        private String namespaceName(Tree site, String packageName) {
            if (packageName.isEmpty()) return "";
            return Arrays.stream(packageName.split("\\.")).map(part -> identifier(site, part)).collect(Collectors.joining("."));
        }

        private String identifier(Tree site, String text) {
            if (!text.matches("[a-zA-Z_$][a-zA-Z_0-9$]*")) throw error(site, "Unsupported identifier " + text);
            // Escape both the separator and '$' so x$0 cannot alias x_d0.
            if (text.contains("$")) return "j_dollar_" + text.replace("_", "_u").replace("$", "_d");
            return RESERVED.contains(text) || text.startsWith("j_") ? "j_" + text : text;
        }

        // Keep the type set rooted at compilation-unit declarations. Local and
        // anonymous classes are never visible through a member-type path.
        private boolean sourceType(Element element) {
            while (element instanceof TypeElement cls && cls.getNestingKind() == NestingKind.MEMBER)
                element = cls.getEnclosingElement();
            if (anonymous.containsKey(element)) return true;
            return types.contains(element);
        }

        // Classpath symbols are contracts for a separate port. Never turn missing
        // project files or unmapped platform APIs into assumed implementations.
        private boolean externalType(TypeElement cls) {
            if (!external || trees.getPath(cls) != null) return false;
            var module = elements.getModuleOf(cls);
            String id = module == null ? "" : module.getQualifiedName().toString();
            return !id.startsWith("java.") && !id.startsWith("jdk.") && !elements.getPackageOf(cls).isUnnamed();
        }

        private void requireBinding(Tree site, TypeElement cls, Element member) {
            String signature = member == null ? "" : member.toString();
            dependencies.add(cls.getQualifiedName() + "\t" + className(site, cls) + "\t" + signature);
        }

        private boolean available(Tree site, TypeElement cls, Element member) {
            if (sourceType(cls)) return true;
            if (!externalType(cls)) return false;
            requireBinding(site, cls, member);
            return true;
        }

        private static boolean inner(TypeElement cls) {
            return cls.getNestingKind() == NestingKind.MEMBER && !cls.getModifiers().contains(STATIC);
        }

        private String qualified(Tree site, TypeElement cls, String local) {
            var pkg = elements.getPackageOf(cls).getQualifiedName();
            if (pkg.contentEquals(Objects.toString(unit.getPackageName(), ""))) return local;
            return namespaceName(site, pkg.toString()) + "." + local;
        }

        private String className(Tree site, TypeElement cls) {
            return qualified(site, cls, localClassName(site, cls));
        }

        private String localClassName(Tree site, TypeElement cls) {
            if (anonymous.containsKey(cls)) return anonymous.get(cls).name();
            if (cls.getNestingKind() == NestingKind.TOP_LEVEL) return name(site, cls.getSimpleName());
            var parts = new ArrayDeque<String>();
            for (Element e = cls; e instanceof TypeElement; e = e.getEnclosingElement())
                parts.addFirst(name(site, e.getSimpleName()).replace("_", "_u"));
            return "j_nested_" + String.join("_n", parts);
        }

        private String receiver(Tree site, Element target) {
            var cls = owner;
            String path = "this";
            while (!target.equals(cls) && !mirrors.isSubtype(mirrors.erasure(cls.asType()), mirrors.erasure(target.asType()))) {
                var info = anonymous.get(cls);
                if (info != null && info.outer() != null) cls = info.outer();
                else if (inner(cls)) cls = (TypeElement) cls.getEnclosingElement();
                else throw error(site, "Missing enclosing instance for " + target);
                path += ".j_outer";
            }
            return path;
        }

        private List<TypeParameterElement> classParameters(TypeElement cls) {
            if (anonymous.containsKey(cls)) return anonymous.get(cls).parameters();
            var parameters = new ArrayList<TypeParameterElement>();
            if (inner(cls)) parameters.addAll(classParameters((TypeElement) cls.getEnclosingElement()));
            parameters.addAll(cls.getTypeParameters());
            return parameters;
        }

        private String parameterName(Tree site, TypeParameterElement parameter) {
            String id = name(site, parameter.getSimpleName());
            var scope = parameter.getGenericElement();
            if (scope instanceof ExecutableElement method && method.getEnclosingElement() instanceof TypeElement cls
                && classParameters(cls).stream().anyMatch(p -> p.getSimpleName().equals(parameter.getSimpleName()))) return "j_method_" + id;
            if (scope instanceof TypeElement cls && inner(cls)) return "j_inner_" + localClassName(site, cls) + "_" + id;
            return id;
        }

        private String parameters(Tree site, List<? extends TypeParameterElement> parameters) {
            if (parameters.isEmpty()) return "";
            var result = new StringJoiner(", ", "<", ">");
            for (var p : parameters) {
                String id = parameterName(site, p);
                var tests = new ArrayList<String>();
                for (var bound : p.getBounds()) {
                    if (bound instanceof TypeVariable variable) {
                        needsConversion = true;
                        tests.add("j_convertible<" + id + ", " + typeName(site, variable) + ">");
                        continue;
                    }
                    if (!(bound instanceof DeclaredType declared)) throw error(site, "Unsupported type parameter bounds " + bound);
                    var cls = (TypeElement) declared.asElement();
                    switch (cls.getQualifiedName().toString()) {
                        case "java.lang.Object" -> {}
                        case "java.lang.Number" -> {
                            imports.add("std.math");
                            tests.add("number<" + id + ">");
                        }
                        case "java.lang.Enum" -> {
                            if (declared.getTypeArguments().size() != 1 || !mirrors.isSameType(declared.getTypeArguments().getFirst(), p.asType()))
                                throw error(site, "Unsupported class bound " + bound);
                            imports.add("std.type_traits");
                            tests.add("is_enum<" + id + ">()");
                        }
                        case "java.lang.Comparable" -> {
                            if (declared.getTypeArguments().isEmpty()) throw error(site, "Raw generic type " + bound);
                            TypeMirror other = declared.getTypeArguments().getFirst();
                            if (other instanceof WildcardType wildcard && wildcard.getSuperBound() != null) other = wildcard.getSuperBound();
                            needsOrdering = true;
                            tests.add("j_ordered<" + id + ", " + typeName(site, other) + ">");
                        }
                        default -> {
                            String constraint;
                            if (cls.getQualifiedName().contentEquals(BYTE_BUF)) {
                                needsNetty = true;
                                constraint = "j_netty.buffer_handle";
                            } else if (cls.getKind() == ElementKind.INTERFACE || projected(declared)) constraint = typeName(site, bound);
                            else if (sourceType(cls) && bounds.contains(cls)) constraint = marker(site, declared);
                            else throw error(site, "Unsupported class bound " + bound);
                            if (p.getBounds().size() == 1) id += ": " + constraint;
                            else tests.add(id + " is " + constraint);
                        }
                    }
                }
                if (!tests.isEmpty()) {
                    var context = new LinkedHashSet<String>();
                    if (site instanceof MethodTree && !symbol(site).getModifiers().contains(STATIC))
                        for (var t : classParameters(owner)) context.add(parameterName(site, t));
                    for (var t : parameters) context.add(parameterName(site, t));
                    String constraint = "j_constraint_" + localClassName(site, owner) + "_" + trees.getSourcePositions().getStartPosition(site)
                        + "_" + id + "<" + String.join(", ", context) + ">";
                    concepts.add("concept " + constraint + " = " + String.join(" && ", tests));
                    id += ": " + constraint;
                }
                result.add(id);
            }
            return result.toString();
        }

        private String marker(Tree site, DeclaredType bound) {
            var cls = (TypeElement) bound.asElement();
            var arguments = new ArrayList<TypeMirror>();
            collectArguments(site, bound, arguments);
            return qualified(site, cls, "j_bound_" + localClassName(site, cls)) + typeArguments(site, arguments);
        }

        private String typeArguments(Tree site, List<? extends TypeMirror> arguments) {
            if (arguments.isEmpty()) return "";
            return arguments.stream().map(t -> typeName(site, t)).collect(Collectors.joining(", ", "<", ">"));
        }

        private void collectArguments(Tree site, DeclaredType type, List<TypeMirror> arguments) {
            var cls = (TypeElement) type.asElement();
            if (inner(cls) && type.getEnclosingType() instanceof DeclaredType outer)
                collectArguments(site, outer, arguments);
            if (type.getTypeArguments().size() != cls.getTypeParameters().size())
                throw error(site, "Raw generic type " + type);
            arguments.addAll(type.getTypeArguments());
        }

        private static String collection(TypeMirror type) {
            if (!(type instanceof DeclaredType declared)) return "";
            return switch (((TypeElement) declared.asElement()).getQualifiedName().toString()) {
                case "java.util.List", "java.util.ArrayList", "com.google.common.collect.ImmutableList" -> "vector";
                case "java.util.Set", "java.util.HashSet", "java.util.EnumSet", "com.google.common.collect.ImmutableSet" -> "hash_set";
                case "java.util.TreeSet", "java.util.SortedSet", "java.util.NavigableSet" -> "set";
                case "java.util.Map", "java.util.HashMap", "java.util.EnumMap", "com.google.common.collect.ImmutableMap" -> "hash_map";
                case "java.util.TreeMap", "java.util.SortedMap", "java.util.NavigableMap" -> "map";
                case "java.util.Deque", "java.util.ArrayDeque", "java.util.Queue" -> "deque";
                default -> "";
            };
        }

        private static boolean range(TypeMirror type) {
            if (!(type instanceof DeclaredType declared)) return false;
            var cls = (TypeElement) declared.asElement();
            return cls.getQualifiedName().contentEquals("java.lang.Iterable") || cls.getQualifiedName().contentEquals("java.util.Collection");
        }

        private static boolean callback(TypeElement cls) {
            String id = cls.getQualifiedName().toString();
            return id.matches("com[.]mojang[.]datafixers[.]util[.]Function([3-9]|1[0-6])")
                || id.startsWith("java.util.function.") || id.equals("java.lang.Runnable") || id.equals("java.util.Comparator");
        }

        // Each wildcard has its own witness, even when two bounds are identical.
        // Only the argument list of a method can introduce these template parameters.
        private final class Captures {
            final List<String> names = new ArrayList<>();
            final List<String> constraints = new ArrayList<>();

            String parameter(VariableTree variable) {
                TypeMirror type = symbol(variable).asType();
                if (stream(type)) {
                    imports.add("std.collections");
                    imports.add("std.collections.sequence");
                    String id = "j_stream_" + names.size();
                    names.add(id + ": iterable<" + streamElement(variable, type) + ">");
                    return id;
                }
                if (!range(type)) return typeName(variable, type, this);
                // Collection need not be a list. Keep the concrete range at the call site.
                var declared = (DeclaredType) type;
                if (declared.getTypeArguments().isEmpty()) throw error(variable, "Raw generic type " + type);
                var element = declared.getTypeArguments().getFirst();
                String concept = "iterable";
                if (element instanceof WildcardType wildcard) {
                    var bound = wildcard.getExtendsBound() != null ? wildcard.getExtendsBound() : wildcard.getSuperBound();
                    if (bound != null) {
                        String typeBound = typeName(variable, bound);
                        String item = "j_item_" + names.size();
                        String conversion = wildcard.getExtendsBound() != null
                            ? "j_accept<JBound>(" + item + ".iterator().next())"
                            : "j_accept<typeof(" + item + ".iterator().next())>(j_value)";
                        needsConversion = true;
                        String check = "j_range_bound_" + localClassName(variable, owner) + "_" + trees.getSourcePositions().getStartPosition(variable);
                        concepts.add("concept " + check + "<R, JBound>(" + item + ": R, j_value: JBound) = requires { " + conversion + " }");
                        constraints.add(check + "<j_range_" + names.size() + ", " + typeBound + ">");
                    }
                } else concept += "<" + typeName(variable, element) + ">";
                imports.add("std.collections");
                String id = "j_range_" + names.size();
                names.add(id + ": " + concept);
                if (declared.asElement().getSimpleName().contentEquals("Collection")) constraints.add(id + " is sized");
                return id;
            }

            String capture(Tree site, WildcardType wildcard) {
                String id = "j_wild_" + names.size();
                names.add(id);
                var upper = wildcard.getExtendsBound();
                var lower = wildcard.getSuperBound();
                if (upper != null || lower != null) {
                    String bound = typeName(site, upper != null ? upper : lower);
                    constraints.add("j_convertible<" + (upper != null ? id + ", " + bound : bound + ", " + id) + ">");
                    needsConversion = true;
                }
                return id;
            }
        }

        private boolean projected(DeclaredType type) {
            if (type.getTypeArguments().stream().noneMatch(t -> t instanceof WildcardType)) return false;
            var cls = (TypeElement) type.asElement();
            return projections.of(cls).contains(Projections.shape(type));
        }

        private String projectionType(Tree site, DeclaredType declared, String shape, boolean definition) {
            var cls = (TypeElement) declared.asElement();
            String id = qualified(site, cls, "j_view_" + shape + "_" + localClassName(site, cls));
            var args = new ArrayList<String>();
            for (int i = 0; i < shape.length(); i++) {
                char direction = shape.charAt(i);
                if (direction == 'u') continue;
                TypeMirror arg = declared.getTypeArguments().get(i);
                if (arg instanceof WildcardType wildcard) arg = direction == 'i' ? wildcard.getSuperBound() : wildcard.getExtendsBound();
                String prefix = !definition ? "" : direction == 'o' ? "out " : direction == 'i' ? "in " : "";
                args.add(prefix + typeName(site, arg));
            }
            return id + (args.isEmpty() ? "" : "<" + String.join(", ", args) + ">");
        }

        // A direct type parameter may occur only on the permitted side of
        // the call. Never claim variance inside an invariant container.
        private boolean exposed(TypeElement cls, String shape, TypeMirror type, boolean input) {
            if (type.getKind() == TypeKind.VOID || type.getKind().isPrimitive()) return true;
            if (type instanceof TypeVariable variable) {
                int position = cls.getTypeParameters().indexOf(variable.asElement());
                if (position < 0) return false;
                char mode = shape.charAt(position);
                return mode == 'v' || mode == (input ? 'i' : 'o');
            }
            return type instanceof DeclaredType declared && declared.getTypeArguments().isEmpty()
                && !inner((TypeElement) declared.asElement());
        }

        private boolean exposed(TypeElement cls, String shape, ExecutableElement method) {
            return method.getKind() == ElementKind.METHOD && method.getModifiers().contains(PUBLIC)
                && !method.getModifiers().contains(STATIC) && method.getTypeParameters().isEmpty()
                && !method.isVarArgs() && exposed(cls, shape, method.getReturnType(), false)
                && method.getParameters().stream().allMatch(p -> exposed(cls, shape, p.asType(), true));
        }

        private final Set<Element> capturedParameters = new HashSet<>();

        private static ReturnTree singleReturn(MethodTree method) {
            if (method.getBody() == null || method.getBody().getStatements().size() != 1) return null;
            return method.getBody().getStatements().getFirst() instanceof ReturnTree ret ? ret : null;
        }

        // Static expression bodies can expose their concrete type even when the
        // Java signature hides it. Follow direct forwarding calls across files.
        private boolean concreteFactoryResult(ExecutableElement method) {
            var visited = new HashSet<ExecutableElement>();
            while (method.getModifiers().contains(STATIC) && visited.add(method)) {
                var path = trees.getPath(method);
                if (path == null || !(path.getLeaf() instanceof MethodTree declaration)) return false;
                var result = singleReturn(declaration);
                if (result == null || result.getExpression() == null) return false;
                var value = TreePath.getPath(path, result.getExpression());
                var actual = trees.getTypeMirror(value);
                if (actual instanceof DeclaredType && !needsInference(actual)) return true;
                if (nullable.contains(method) || !(value.getLeaf() instanceof MethodInvocationTree)
                    || !(trees.getElement(value) instanceof ExecutableElement next)) return false;
                method = next;
            }
            return false;
        }

        // javac captures the receiver before member selection. The original declaration
        // tells us whether this is a restricted view or an inferred method input.
        private void checkViewMember(ExpressionTree receiver, Element member) {
            while (receiver instanceof ParenthesizedTree group) receiver = group.getExpression();
            var origin = symbol(receiver);
            TypeMirror declared = switch (origin) {
                case VariableElement variable -> variable.asType();
                case ExecutableElement method -> method.getReturnType();
                case null, default -> type(receiver);
            };
            if (!(declared instanceof DeclaredType view) || !projected(view)) return;
            var cls = (TypeElement) view.asElement();
            if ((!sourceType(cls) && !externalType(cls)) || !collection(view).isEmpty() || callback(cls)
                || pair(cls.getQualifiedName().toString())) return;
            if (origin instanceof ExecutableElement factory && concreteFactoryResult(factory)) return;
            if (origin instanceof VariableElement variable) {
                if (capturedParameters.contains(variable)) return;
                if ((variable.getModifiers().contains(FINAL) || variable.getKind() == ElementKind.LOCAL_VARIABLE)
                    && trees.getTree(variable) instanceof VariableTree tree && paths.containsKey(tree)
                    && specialization(view, tree.getInitializer()) != view) return;
            }
            if (member instanceof ExecutableElement method && member.getEnclosingElement().equals(cls)
                && exposed(cls, Projections.shape(view), method)) return;
            throw error(receiver, "Unsupported wildcard view member " + member.getSimpleName());
        }

        private void emitProjections(ClassTree site) {
            for (var shape : projections.of(owner)) {
                line("interface " + projectionType(site, (DeclaredType) owner.asType(), shape, true) + " {");
                depth++;
                for (var member : owner.getEnclosedElements()) {
                    if (!(member instanceof ExecutableElement method) || !exposed(owner, shape, method)) continue;
                    // Synthesized record methods other than accessors are not emitted.
                    if (owner.getKind() == ElementKind.RECORD && trees.getTree(method) == null && elements.recordComponentFor(method) == null) continue;
                    var params = new StringJoiner(", ", "(", ")");
                    for (var p : method.getParameters()) params.add(name(site, p.getSimpleName()) + ": " + declaredType(p, typeName(site, p.asType())));
                    var result = method.getReturnType();
                    String suffix = result.getKind() == TypeKind.VOID ? "" : ": " + declaredType(method, typeName(site, result));
                    line("fun " + name(site, method.getSimpleName()) + params + suffix);
                }
                depth--;
                line("}");
            }
        }

        private String typeName(Tree site, TypeMirror t) {
            return typeName(site, t, null);
        }

        private String typeName(Tree site, TypeMirror t, Captures captures) {
            return switch (t.getKind()) {
                case BOOLEAN -> "bool";
                case BYTE -> "int8";
                case SHORT -> "int16";
                case CHAR -> "char16";
                case LONG -> "int64";
                case INT, FLOAT, DOUBLE, VOID -> t.getKind().name().toLowerCase(Locale.ROOT);
                case ARRAY -> {
                    imports.add("std.collections");
                    yield "vector<" + typeName(site, ((ArrayType) t).getComponentType(), captures) + ">";
                }
                case TYPEVAR -> {
                    var parameter = (TypeParameterElement) ((TypeVariable) t).asElement();
                    if (!(parameter.getGenericElement() instanceof Parameterizable declaration) || !declaration.getTypeParameters().contains(parameter))
                        throw error(site, "Captured wildcard type");
                    yield parameterName(site, parameter);
                }
                case WILDCARD -> {
                    if (captures == null) throw error(site, "Unsupported wildcard outside method inputs " + t);
                    yield captures.capture(site, (WildcardType) t);
                }
                case DECLARED -> {
                    var declared = (DeclaredType) t;
                    var element = (TypeElement) declared.asElement();
                    switch (element.getQualifiedName().toString()) {
                        case "java.lang.Class", "java.lang.StringBuilder" -> {
                            adapters.add("j_types.jvav");
                            imports.add("j_types");
                            yield javaType(t, "java.lang.Class") ? "j_types.class_token" : "j_types.text_builder";
                        }
                        case UUID -> {
                            adapters.add("j_uuid.jvav");
                            imports.add("j_uuid");
                            yield "j_uuid.uuid_value";
                        }
                        case PATH -> {
                            imports.add("std.io.filesystem");
                            yield "std.io.filesystem.path";
                        }
                        case "java.util.concurrent.Executor" -> { imports.add("std.concurrency.thread"); yield "std.concurrency.thread.thread_pool"; }
                        case FUTURE, STAGE -> { yield futureType(site, declared, captures); }
                        case "java.lang.Void" -> {
                            adapters.add("j_future.jvav");
                            yield "j_future.unit_value";
                        }
                    }
                    if (element.getQualifiedName().contentEquals(BYTE_BUF)) {
                        needsNetty = true;
                        yield "j_netty.byte_buf";
                    }
                    var nativeType = nativeDfu(element.getQualifiedName().toString());
                    if (nativeType != null) yield dfuType(site, declared, nativeType, captures);
                    if (closeable(element)) {
                        needsCleanup = true;
                        yield "j_cleanup.closeable";
                    }
                    if (element.getQualifiedName().contentEquals("java.lang.String")) yield "string";
                    if (element.getQualifiedName().contentEquals("java.lang.Object")) yield "object";
                    switch (element.getQualifiedName().toString()) {
                        case "org.slf4j.Logger" -> {
                            imports.add("std.io.logging");
                            yield "named_logger";
                        }
                        case "java.util.Map.Entry", "com.mojang.datafixers.util.Pair", "org.apache.commons.lang3.tuple.Pair" -> {
                            imports.add("std.utility");
                            var arguments = declared.getTypeArguments();
                            if (arguments.size() != 2) throw error(site, "Raw generic type " + t);
                            yield "pair<" + typeName(site, arguments.getFirst(), captures) + ", " + typeName(site, arguments.getLast(), captures) + ">";
                        }
                        case "java.util.OptionalInt" -> { yield "int?"; }
                        case "java.util.OptionalLong" -> { yield "int64?"; }
                        case "java.util.OptionalDouble" -> { yield "double?"; }
                    }
                    if (element.getQualifiedName().contentEquals("java.util.Optional")) {
                        if (declared.getTypeArguments().isEmpty()) throw error(site, "Raw generic type " + t);
                        yield optionalType(typeName(site, declared.getTypeArguments().getFirst(), captures));
                    }
                    if (javaType(t, "java.util.Iterator")) {
                        ranges();
                        yield "j_ranges.cursor<" + singleTypeArgument(site, t) + ">";
                    }
                    if (stream(t) || range(t)) {
                        ranges();
                        String item = stream(t) ? streamElement(site, t) : singleTypeArgument(site, t);
                        yield (stream(t) ? "j_ranges.pipeline<" : "j_ranges.traversal<") + item + ">";
                    }
                    if (callback(element)) yield functionType(site, descriptor(site, declared), captures);
                    String target = collection(t);
                    if (!target.isEmpty()) imports.add("std.collections");
                    else if (available(site, element, null)) {
                        if (captures == null && projected(declared)) {
                            String projected = projectionType(site, declared, Projections.shape(declared), false);
                            if (externalType(element))
                                dependencies.add(element.getQualifiedName() + "\t" + projected + "\t<wildcard view>");
                            yield projected;
                        }
                        target = className(site, element);
                    }
                    else {
                        try {
                            yield typeName(site, mirrors.unboxedType(t));
                        } catch (IllegalArgumentException ignored) {
                            throw error(site, "Unmapped Java type " + t);
                        }
                    }
                    var arguments = new ArrayList<TypeMirror>();
                    collectArguments(site, declared, arguments);
                    if (arguments.isEmpty()) yield target;
                    yield target + arguments.stream().map(a -> typeName(site, a, captures)).collect(Collectors.joining(", ", "<", ">"));
                }
                default -> throw error(site, "Unsupported type " + t);
            };
        }

        private void collectTypes(ClassTree cls, List<ClassTree> family) {
            family.add(cls);
            for (var member : cls.getMembers()) {
                if (member instanceof ClassTree nested) collectTypes(nested, family);
            }
        }

        private Set<String> nestMembers(List<ClassTree> family) {
            var members = new LinkedHashSet<String>();
            for (var cls : family) {
                var type = (TypeElement) symbol(cls);
                if (type.getKind() != ElementKind.ANNOTATION_TYPE && !(type.getKind() == ElementKind.ENUM && plainEnum(type)))
                    members.add(className(cls, type));
                if (separateStatics(type) && cls.getMembers().stream().anyMatch(m -> (m instanceof MethodTree || m instanceof VariableTree)
                    && symbol(m).getModifiers().contains(STATIC))) members.add(staticOwner(cls, type));
            }
            for (var entry : anonymous.entrySet()) {
                Element root = entry.getKey();
                for (Element e = root; e != null; e = e.getEnclosingElement()) if (e instanceof TypeElement cls) root = cls;
                if (root.equals(symbol(family.getFirst()))) members.add(entry.getValue().name());
            }
            return members;
        }

        private String privateAccess(String current) {
            String friends = nest.stream().filter(n -> !n.equals(current)).collect(Collectors.joining(", "));
            return friends.isEmpty() ? "private " : "friend(" + friends + ") private ";
        }

        String render() {
            if (unit.getModule() != null || !unit.getPackageAnnotations().isEmpty()) throw error(unit, "Module and package annotations are unsupported");
            for (var decl : unit.getTypeDecls()) {
                if (!(decl instanceof ClassTree top)) throw error(decl, "Expected an ordinary class");
                var family = new ArrayList<ClassTree>();
                collectTypes(top, family);
                nest = nestMembers(family);
                for (var cls : family) {
                    owner = (TypeElement) symbol(cls);
                    privateAccess = privateAccess(className(cls, owner));
                    if (!body.isEmpty()) body.append('\n');
                    emitProjections(cls);
                    switch (cls.getKind()) {
                        case CLASS, RECORD -> emitClass(cls);
                        case INTERFACE -> emitInterface(cls);
                        case ENUM -> {
                            emitEnum(cls);
                            emitEnumMethods(cls);
                        }
                        case ANNOTATION_TYPE -> emitAnnotationType(cls);
                        default -> throw error(cls, cls == top ? "Expected an ordinary class" : "Unsupported nested type " + cls.getKind());
                    }
                }
            }
            for (var declaration : lifted.values()) body.append('\n').append(declaration);
            if (entry != null && namespace.isEmpty()) body.append('\n').append(entryPoint());
            var result = new StringBuilder();
            if (!namespace.isEmpty()) result.append("namespace ").append(namespace).append("\n\n");
            for (var item : imports) result.append("import ").append(item).append('\n');
            if (!imports.isEmpty()) result.append('\n');
            for (String concept : concepts) result.append(concept).append("\n\n");
            return result.append(body).toString();
        }

        private String entryPoint() {
            var cls = (TypeElement) symbol(entry).getEnclosingElement();
            return "fun main() { " + staticOwner(entry, cls) + ".main() }\n";
        }

        private void checkModifiers(Tree site, ModifiersTree modifiers, Modifier... allowed) {
            for (var modifier : modifiers.getFlags()) {
                if (!Arrays.asList(allowed).contains(modifier)) throw error(site, "Unsupported modifier " + modifier);
            }
        }

        private String annotation(AnnotationTree use) {
            var cls = (TypeElement) symbol(use.getAnnotationType());
            if (sourceType(cls)) {
                var args = new StringJoiner(", ");
                for (var arg : use.getArguments()) {
                    if (arg instanceof AssignmentTree a) {
                        var key = (IdentifierTree) a.getVariable();
                        args.add(name(key, key.getName()) + ": " + expr(a.getExpression()));
                    } else args.add("value: " + expr(arg));
                }
                return "[" + className(use, cls) + (args.length() == 0 ? "" : "(" + args + ")") + "]";
            }
            // External annotations have no local schema. Preserve their spelling
            // and resolved identity for reflection without executing processors.
            metadata = true;
            return "[j_java_annotation(" + quoted(use, cls.getQualifiedName().toString()) + ", " + quoted(use, use.toString()) + ")]";
        }

        private void annotations(ModifiersTree modifiers) {
            for (var use : modifiers.getAnnotations()) line(annotation(use));
        }

        private void emitAnnotationType(ClassTree cls) {
            var fields = new StringJoiner(", ", "(", ")");
            for (var member : cls.getMembers()) {
                if (member instanceof ClassTree) continue;
                if (!(member instanceof MethodTree m)) throw error(member, "Unsupported annotation member");
                var t = type(m.getReturnType());
                if (!t.getKind().isPrimitive() && !t.toString().equals("java.lang.String"))
                    throw error(m, "Unsupported annotation element type " + t);
                var field = "val " + name(m, m.getName()) + ": " + typeName(m, t);
                if (m.getDefaultValue() instanceof ExpressionTree value) field += " = " + expr(value);
                fields.add(field);
            }
            annotations(cls.getModifiers());
            if (owner.getAnnotation(java.lang.annotation.Repeatable.class) != null) line("[repeatable]");
            line("annotation struct " + className(cls, owner) + fields);
        }

        private String visibility(Set<Modifier> flags) {
            if (flags.contains(PRIVATE)) return privateAccess;
            return flags.contains(PROTECTED) ? "protected internal " : "";
        }

        private String fieldName(Tree site, Element field) {
            String id = name(site, field.getSimpleName());
            if (field.getEnclosingElement().getKind() == ElementKind.RECORD && !field.getModifiers().contains(STATIC))
                return "j_component_" + id;
            return id;
        }

        private String optionalType(String type) {
            return type.contains(" -> ") ? "(" + type + ")?" : type + "?";
        }

        private String declaredType(Element declaration, String type) {
            return nullable.contains(declaration) ? optionalType(type) : type;
        }

        private String variableType(VariableTree var) {
            var type = symbol(var).asType();
            if (symbol(var).getModifiers().contains(FINAL)) type = specialization(type, var.getInitializer());
            return declaredType(symbol(var), typeName(var, type));
        }

        private String field(VariableTree var) {
            checkModifiers(var, var.getModifiers(), PUBLIC, PRIVATE, PROTECTED, FINAL);
            var flags = var.getModifiers().getFlags();
            return visibility(flags) + (flags.contains(FINAL) ? "val " : "mut var ") + fieldName(var, symbol(var)) + ": " + variableType(var);
        }

        private String binding(VariableTree var) {
            return name(var, var.getName()) + ": " + variableType(var);
        }

        private String storage(Tree site, VariableElement field) {
            String cls = className(site, (TypeElement) field.getEnclosingElement());
            return "j_static_" + cls.length() + "_" + cls + "_" + name(site, field.getSimpleName());
        }

        private String constant(Tree site, Object value) {
            return switch (value) {
                case String text -> quoted(site, text);
                case Character c -> "(" + (int) c + " as char16)";
                case Long l -> "(" + l + " as int64)";
                case Float f when !Float.isFinite(f) -> throw error(site, "Non-finite float constant");
                case Double d when !Double.isFinite(d) -> throw error(site, "Non-finite double constant");
                case Float f -> f + "f";
                default -> value.toString();
            };
        }

        private boolean needsInitializerMethod(VariableTree field) {
            return field.getInitializer() != null && !(field.getInitializer() instanceof LiteralTree)
                && ((VariableElement) symbol(field)).getConstantValue() == null;
        }

        private String zeroValue(VariableTree field) {
            if (nullable.contains(symbol(field))) return "null";
            return switch (symbol(field).asType().getKind()) {
                case BOOLEAN -> "false";
                case FLOAT -> "0.0f";
                case DOUBLE -> "0.0";
                case BYTE, SHORT, INT, LONG, CHAR -> "0";
                default -> throw error(field, "Reference field needs an initializer");
            };
        }

        private void emitStorage(VariableTree field) {
            checkModifiers(field, field.getModifiers(), PUBLIC, PRIVATE, PROTECTED, STATIC, FINAL);
            var variable = (VariableElement) symbol(field);
            boolean immutable = variable.getModifiers().contains(FINAL);
            var init = field.getInitializer();
            String value;
            if (variable.getConstantValue() != null) value = constant(field, variable.getConstantValue());
            else if (needsInitializerMethod(field)) value = staticOwner(field, owner) + ".j_init_" + name(field, field.getName()) + "()";
            else if (init != null) value = assigned(variable, init);
            else if (immutable) throw error(field, "Uninitialized static final field");
            else value = zeroValue(field);
            annotations(field.getModifiers());
            line((immutable ? "private val " : "private var ") + storage(field, variable) + ": " + variableType(field) + " = " + value);
        }

        // Global bindings are file-local in Jvav. Provide static accessors for
        // Java fields that may be used from another compilation unit.
        private void emitAccessors(VariableTree field) {
            var variable = (VariableElement) symbol(field);
            String id = name(field, field.getName());
            String t = variableType(field);
            // Initializers can call private constructors and methods of the class.
            if (needsInitializerMethod(field)) {
                String value = variable.getKind() == ElementKind.ENUM_CONSTANT ? enumInitializer(field, variable) : assigned(variable, field.getInitializer());
                line("internal static fun j_init_" + id + "(): " + t + " = " + value);
            }
            if (variable.getModifiers().contains(PRIVATE)) return;
            String slot = storage(field, variable);
            line("static fun j_get_" + id + "(): " + t + " = " + slot);
            if (!variable.getModifiers().contains(FINAL)) line("static fun j_set_" + id + "(value: " + t + ") { " + slot + " = value }");
        }

        private boolean hasBase(TypeElement cls) {
            return cls.getKind() == ElementKind.CLASS && cls.getSuperclass() instanceof DeclaredType base
                && !((TypeElement) base.asElement()).getQualifiedName().contentEquals("java.lang.Object");
        }

        private String bases(ClassTree cls, boolean initializeBase) {
            var bases = new ArrayList<String>();
            if (hasBase(owner)) {
                var base = (DeclaredType) owner.getSuperclass();
                if (inner((TypeElement) base.asElement())) throw error(cls, "Extending an inner class needs an enclosing instance");
                bases.add(baseName(cls.getExtendsClause(), base) + (initializeBase ? "()" : ""));
            }
            for (var iface : cls.getImplementsClause()) bases.add(baseName(iface, (DeclaredType) type(iface)));
            if (bounds.contains(owner)) bases.add(marker(cls, (DeclaredType) owner.asType()));
            for (String shape : projections.of(owner)) bases.add(projectionType(cls, (DeclaredType) owner.asType(), shape, false));
            return bases.isEmpty() ? "" : " : " + String.join(", ", bases);
        }

        private String baseName(Tree site, DeclaredType base) {
            if (!dfuBase((TypeElement) base.asElement()) && !closeable(base.asElement()) && !available(site, (TypeElement) base.asElement(), null)) throw error(site, "Unmapped base type " + base);
            return typeName(site, base);
        }

        // Check each Java declaration in the ancestor graph, including indirect
        // interfaces. An annotation alone cannot distinguish overloads.
        private boolean overrides(ExecutableElement method) {
            var pending = new ArrayDeque<TypeMirror>(mirrors.directSupertypes(owner.asType()));
            var visited = new HashSet<TypeElement>();
            while (!pending.isEmpty()) {
                var base = pending.removeFirst();
                if (!(base instanceof DeclaredType parent)) continue;
                var cls = (TypeElement) parent.asElement();
                if ((!sourceType(cls) && !dfuBase(cls) && !closeable(cls) && !externalType(cls)) || !visited.add(cls)) continue;
                for (var member : cls.getEnclosedElements()) {
                    if (member.getKind() == ElementKind.METHOD && member.getSimpleName().equals(method.getSimpleName())
                        && elements.overrides(method, (ExecutableElement) member, owner)) return true;
                }
                pending.addAll(mirrors.directSupertypes(base));
            }
            return false;
        }

        private String dispatch(ExecutableElement method) {
            var flags = method.getModifiers();
            if (flags.contains(STATIC)) return "static ";
            if (flags.contains(PRIVATE) || method.getKind() == ElementKind.CONSTRUCTOR || !method.getTypeParameters().isEmpty()) return "";
            boolean override = overrides(method) || projections.of(owner).stream().anyMatch(shape -> exposed(owner, shape, method));
            if (owner.getKind() == ElementKind.INTERFACE) return override ? "override " : "";
            if (flags.contains(ABSTRACT)) return override ? "abstract override " : "abstract ";
            if (override) return flags.contains(FINAL) ? "final override " : "override ";
            return flags.contains(FINAL) || owner.getModifiers().contains(FINAL) ? "" : "virtual ";
        }

        // Java shares one set of static members across all type arguments.
        private boolean separateStatics(TypeElement cls) {
            return cls.getKind() == ElementKind.INTERFACE || !classParameters(cls).isEmpty();
        }

        private String staticOwner(Tree site, TypeElement cls) {
            String local = localClassName(site, cls);
            return qualified(site, cls, separateStatics(cls) ? "j_statics_" + local : local);
        }

        private void emitInterface(ClassTree cls) {
            checkModifiers(cls, cls.getModifiers(), PUBLIC, PRIVATE, PROTECTED, STATIC, ABSTRACT);
            String template = parameters(cls, owner.getTypeParameters());
            String parents = bases(cls, false);
            var statics = new ArrayList<Tree>();
            var methods = new ArrayList<MethodTree>();
            for (var member : cls.getMembers()) {
                if (member instanceof ClassTree) continue;
                if (member instanceof VariableTree field) {
                    emitStorage(field);
                    statics.add(field);
                } else if (member instanceof MethodTree method) {
                    if (symbol(method).getModifiers().contains(STATIC)) statics.add(method);
                    else if (symbol(method).getModifiers().contains(PRIVATE)) throw error(method, "Private interface instance method");
                    else methods.add(method);
                } else throw error(member, "Unsupported interface member");
            }
            annotations(cls.getModifiers());
            line("interface " + className(cls, owner) + template + parents + " {");
            depth++;
            for (var method : methods) emitMethod(method);
            depth--;
            line("}");
            if (elements.isFunctionalInterface(owner) && owner.getInterfaces().isEmpty()) {
                var method = sam(cls, owner);
                var signature = (ExecutableType) method.asType();
                var values = new ArrayList<String>();
                String args = lambdaParameters(cls, signature, values);
                String result = typeName(cls, signature.getReturnType());
                String function = functionType(cls, signature, null);
                String adapter = adapterName(cls, owner);
                // An object retains the closure environment, including bound receivers.
                line("final class " + adapter + template + " : " + typeName(cls, owner.asType()) + " {");
                depth++;
                line("private val j_target: object");
                line(adapter + "(callback: " + function + ") { this.j_target = callback }");
                line("override fun " + name(cls, method.getSimpleName()) + "(" + args + ")" + (result.equals("void") ? "" : ": " + result) + " {");
                depth++;
                line("val j_call = this.j_target as " + function);
                line((result.equals("void") ? "" : "return ") + "j_call(" + String.join(", ", values) + ")");
                depth--;
                line("}");
                depth--;
                line("}");
            }
            emitStaticOwner(cls, statics);
        }

        private void emitStaticOwner(ClassTree cls, List<? extends Tree> statics) {
            if (statics.isEmpty()) return;
            String shared = staticOwner(cls, owner);
            privateAccess = privateAccess(shared);
            line("final class " + shared + " {");
            depth++;
            for (var member : statics) {
                if (member instanceof VariableTree field) emitAccessors(field);
                else emitMethod((MethodTree) member);
            }
            depth--;
            line("}");
        }

        private boolean plainEnum(TypeElement cls) {
            return plainEnums.computeIfAbsent(cls, key -> {
                var decl = trees.getTree(key);
                if (decl == null || !key.getInterfaces().isEmpty()) return false;
                for (var member : decl.getMembers()) {
                    if (member instanceof ClassTree) continue;
                    if (member instanceof MethodTree m && m.getReturnType() == null && trees.getSourcePositions().getEndPosition(m) < 0) continue;
                    if (!(member instanceof VariableTree f) || !f.getModifiers().getAnnotations().isEmpty()
                        || !(f.getInitializer() instanceof NewClassTree n) || n.getClassBody() != null || !n.getArguments().isEmpty()
                        || trees.getElement(new TreePath(trees.getPath(key), f)).getKind() != ElementKind.ENUM_CONSTANT) return false;
                }
                return true;
            });
        }

        private String enumInitializer(VariableTree field, VariableElement variable) {
            var init = (NewClassTree) field.getInitializer();
            if (init.getClassBody() != null) throw error(field, "Enum constant with a class body");
            int ordinal = 0;
            for (var member : owner.getEnclosedElements()) {
                if (member.equals(variable)) break;
                if (member.getKind() == ElementKind.ENUM_CONSTANT) ordinal++;
            }
            String arguments = args(init, (ExecutableElement) symbol(init), init.getArguments());
            String suffix = init.getArguments().isEmpty() ? ")" : ", " + arguments.substring(1);
            return className(field, owner) + "(" + ordinal + ", " + quoted(field, field.getName().toString()) + suffix;
        }

        private String enumHelper(Tree site, TypeElement cls) {
            return qualified(site, cls, "j_enum_" + localClassName(site, cls));
        }

        private String enumConstant(Tree site, TypeElement cls, Element constant) {
            String id = name(site, constant.getSimpleName());
            return className(site, cls) + "." + (plainEnum(cls) ? id : "j_get_" + id + "()");
        }

        private void emitEnumMethods(ClassTree site) {
            imports.add("std.collections");
            String type = className(site, owner);
            var constants = owner.getEnclosedElements().stream().filter(e -> e.getKind() == ElementKind.ENUM_CONSTANT).toList();
            line("final class " + enumHelper(site, owner) + " {");
            depth++;
            line("static fun values(): vector<" + type + "> {");
            depth++;
            line("val result = vector<" + type + ">()");
            line("result.reserve(" + constants.size() + ")");
            for (var constant : constants) line("result.push_back(" + enumConstant(site, owner, constant) + ")");
            line("return result");
            depth--;
            line("}");
            if (exceptions.enumLookups.contains(owner)) {
                line("static fun valueOf(key: string?): " + type + " {");
                depth++;
                line("if (key == null) throw j_java_errors.code.java_lang_NullPointerException");
                for (var constant : constants)
                    line("if (key!! == " + quoted(site, constant.getSimpleName().toString()) + ") return " + enumConstant(site, owner, constant));
                line("throw j_java_errors.code.java_lang_IllegalArgumentException");
                depth--;
                line("}");
            }
            depth--;
            line("}");
        }

        private void emitEnum(ClassTree cls) {
            if (!plainEnum(owner)) {
                emitClass(cls);
                return;
            }
            var values = new StringJoiner(", ");
            for (var member : cls.getMembers()) {
                if (member instanceof VariableTree value) values.add(name(value, value.getName()));
            }
            if (values.length() == 0) throw error(cls, "Empty enum");
            annotations(cls.getModifiers());
            line("enum " + className(cls, owner) + " { " + values + " }");
            line("fun " + className(cls, owner) + ".hash_code(): usize = this as usize");
        }

        private void emitRecordAccessors(ClassTree cls, List<MethodTree> methods) {
            for (var component : owner.getRecordComponents()) {
                var getter = component.getAccessor();
                if (methods.stream().anyMatch(m -> getter.equals(symbol(m)))) continue;
                String id = name(cls, component.getSimpleName());
                line(dispatch(getter) + "fun " + id + "(): " + typeName(cls, component.asType()) + " = this.j_component_" + id);
            }
        }

        private String anonymousBases(ClassTree tree, Anonymous info) {
            var parents = new ArrayList<String>();
            if (hasBase(owner)) {
                var base = (DeclaredType) owner.getSuperclass();
                if (inner((TypeElement) base.asElement())) throw error(tree, "Anonymous subclass of inner class");
                parents.add(baseName(tree, base) + "(" + String.join(", ", info.baseArguments()) + ")");
            }
            for (var iface : owner.getInterfaces()) {
                var declared = (DeclaredType) iface;
                if (!callback((TypeElement) declared.asElement())) parents.add(baseName(tree, declared));
            }
            return parents.isEmpty() ? "" : " : " + String.join(", ", parents);
        }

        private String anonymousObject(NewClassTree site, ExecutableElement ctor, TypeElement cls) {
            var tree = site.getClassBody();
            if (!anonymous.containsKey(cls) || site.getEnclosingExpression() != null || anonymous.containsKey(owner))
                throw error(site, "Unsupported nested or qualified anonymous class");
            var info = new Anonymous(anonymous.get(cls).name(), null, new ArrayList<>(), new LinkedHashMap<>(), new ArrayList<>(), new ArrayList<>());
            var arguments = new ArrayList<String>();
            var inputs = argumentValues(site, ctor, site.getArguments());
            for (int i = 0; i < inputs.size(); i++) {
                String field = "j_base_" + i;
                info.fields().add(field + ": " + typeName(site, ctor.getParameters().get(i).asType()));
                info.baseArguments().add(field);
                arguments.add(inputs.get(i));
            }
            // Only references outside the anonymous declaration become fields.
            // A method parameter shadowing a captured name has a different symbol.
            var locals = new LinkedHashMap<VariableElement, IdentifierTree>();
            class References extends TreeScanner<Void, Void> {
                boolean outer;
                private void inspect(Element e) {
                    if (e == null || e.getModifiers().contains(STATIC) || !(e.getEnclosingElement() instanceof TypeElement target)) return;
                    if ((e.getKind().isField() || e.getKind() == ElementKind.METHOD) && !mirrors.isSubtype(mirrors.erasure(cls.asType()), mirrors.erasure(target.asType()))) outer = true;
                }
                @Override public Void visitIdentifier(IdentifierTree id, Void unused) {
                    var e = symbol(id);
                    if (e instanceof VariableElement var && !var.getKind().isField()) {
                        for (Element scope = e; scope != null; scope = scope.getEnclosingElement()) if (scope.equals(cls)) return null;
                        locals.putIfAbsent(var, id);
                    } else inspect(e);
                    return null;
                }
                @Override public Void visitMemberSelect(MemberSelectTree member, Void unused) {
                    if (member.getIdentifier().contentEquals("this")) outer = true;
                    return super.visitMemberSelect(member, unused);
                }
                @Override public Void visitMethod(MethodTree method, Void unused) {
                    // javac synthesizes forwarding parameters such as x$0. Their
                    // actual inputs already come from the new expression.
                    return method.getReturnType() == null ? null : super.visitMethod(method, unused);
                }
                @Override public Void visitClass(ClassTree nested, Void unused) {
                    if (nested != tree) throw error(nested, "Nested type in anonymous class");
                    return super.visitClass(nested, unused);
                }
            }
            var refs = new References();
            refs.scan(tree, null);
            if (refs.outer) {
                info = new Anonymous(info.name(), owner, info.parameters(), info.captures(), info.fields(), info.baseArguments());
                info.fields().add("private val j_outer: " + typeName(site, owner.asType()));
                arguments.add("this");
            }
            for (var entry : locals.entrySet()) {
                var variable = entry.getKey();
                String field = "j_capture_" + info.captures().size();
                info.captures().put(variable, field);
                info.fields().add("private val " + field + ": " + declaredType(variable, typeName(site, variable.asType())));
                arguments.add(assigned(variable, entry.getValue()));
            }
            for (var path = paths.get(site).getParentPath(); path != null; path = path.getParentPath()) {
                if (path.getLeaf() instanceof MethodTree method) {
                    var enclosing = (ExecutableElement) symbol(method);
                    if (!enclosing.getModifiers().contains(STATIC)) info.parameters().addAll(classParameters(owner));
                    info.parameters().addAll(enclosing.getTypeParameters());
                    break;
                }
                if (path.getLeaf() instanceof VariableTree v && symbol(v).getKind().isField()) {
                    if (!symbol(v).getModifiers().contains(STATIC)) info.parameters().addAll(classParameters(owner));
                    break;
                }
            }
            anonymous.put(cls, info);
            if (!lifted.containsKey(cls)) liftAnonymous(tree, cls);
            String init = info.name() + typeArguments(site, info.parameters().stream().map(TypeParameterElement::asType).toList()) + "(" + String.join(", ", arguments) + ")";
            if (cls.getInterfaces().size() == 1 && cls.getInterfaces().getFirst() instanceof DeclaredType iface && callback((TypeElement) iface.asElement())) {
                var method = sam(site, (TypeElement) iface.asElement());
                var signature = descriptor(site, iface);
                var values = new ArrayList<String>();
                String params = lambdaParameters(site, signature, values);
                String body = "j_instance." + name(site, method.getSimpleName()) + "(" + String.join(", ", values) + ")";
                return "do { val j_instance = " + init + "; val j_function: " + typeName(site, iface) + " = " + closure(site, iface, params, body) + "; j_function }";
            }
            return init;
        }

        private void liftAnonymous(ClassTree tree, TypeElement cls) {
            int start = body.length();
            int savedDepth = depth;
            var enclosing = owner;
            String access = privateAccess;
            var copies = new HashSet<>(copiedParameters);
            var guards = new ArrayDeque<>(cleanups);
            try {
                owner = cls;
                depth = 0;
                cleanups.clear();
                privateAccess = privateAccess(className(tree, cls));
                emitClass(tree);
                lifted.put(cls, body.substring(start));
            } finally {
                body.setLength(start);
                depth = savedDepth;
                owner = enclosing;
                privateAccess = access;
                copiedParameters.clear();
                copiedParameters.addAll(copies);
                cleanups.clear();
                cleanups.addAll(guards);
            }
        }

        private void emitClass(ClassTree cls) {
            checkModifiers(cls, cls.getModifiers(), PUBLIC, PRIVATE, PROTECTED, STATIC, FINAL, ABSTRACT);
            String template = parameters(cls, classParameters(owner));
            boolean record = cls.getKind() == Tree.Kind.RECORD;
            boolean enumeration = cls.getKind() == Tree.Kind.ENUM;
            var fields = new ArrayList<VariableTree>();
            var statics = new ArrayList<VariableTree>();
            var methods = new ArrayList<MethodTree>();
            var ctors = new ArrayList<MethodTree>();
            for (Tree member : cls.getMembers()) {
                if (member instanceof ClassTree) continue;
                if (member instanceof VariableTree field) {
                    if (symbol(field).getModifiers().contains(STATIC)) statics.add(field);
                    else fields.add(field);
                } else if (member instanceof MethodTree method) {
                    // javac inserts a default constructor during attribution.
                    if (method.getReturnType() == null && (anonymous.containsKey(owner) || trees.getSourcePositions().getEndPosition(member) < 0)) continue;
                    if (method.getReturnType() == null) ctors.add(method);
                    methods.add(method);
                } else throw error(member, "Unsupported class member " + member.getKind());
            }
            MethodTree primary = !record && !enumeration && ctors.size() == 1 && isPrimary(ctors.getFirst(), fields) ? ctors.getFirst() : null;
            boolean implicitRecord = record && ctors.stream().noneMatch(c -> elements.isCanonicalConstructor((ExecutableElement) symbol(c)));
            boolean secondary = primary == null && !ctors.isEmpty();
            var info = anonymous.get(owner);
            String parents = info == null ? bases(cls, !secondary) : anonymousBases(cls, info);
            if (bounds.contains(owner)) line("interface " + marker(cls, (DeclaredType) owner.asType()) + " {}");
            for (var field : statics) emitStorage(field);
            var params = new ArrayList<String>();
            if (info != null) params.addAll(info.fields());
            String outer = inner(owner) ? "val j_outer: " + typeName(cls, owner.getEnclosingElement().asType()) : "";
            if (!outer.isEmpty() && !secondary) params.add(outer);
            if (primary != null || implicitRecord) {
                for (var f : fields) {
                    String prefix = f.getModifiers().getAnnotations().stream().map(a -> annotation(a) + " ").collect(Collectors.joining());
                    params.add(prefix + field(f));
                }
            }
            String kind = owner.getModifiers().contains(ABSTRACT) ? "abstract class " : owner.getModifiers().contains(FINAL) ? "final class " : "class ";
            annotations(cls.getModifiers());
            String parameters = params.isEmpty() && !implicitRecord ? "" : "(" + String.join(", ", params) + ")";
            line(kind + className(cls, owner) + template + parameters + parents + " {");
            depth++;
            if (projections.needsClassToken(owner)) {
                boolean inherited = hasBase(owner) && projections.needsClassToken((TypeElement) ((DeclaredType) owner.getSuperclass()).asElement());
                String dispatch = inherited ? "override " : owner.getModifiers().contains(FINAL) ? "" : "virtual ";
                line(dispatch + "fun j_runtime_class(): j_types.class_token = " + classLiteral(cls, owner.asType()));
            }
            if (enumeration) {
                line("private val j_ordinal: int");
                line("private val j_name: string");
                line("fun ordinal(): int = j_ordinal");
                line("fun hash_code(): usize = j_ordinal as usize");
                line("fun name(): string = j_name");
                if (ctors.isEmpty()) line("private " + className(cls, owner) + "(index: int, label: string) { this.j_ordinal = index; this.j_name = label }");
            }
            if (template.isEmpty()) for (var field : statics) emitAccessors(field);
            if (secondary && !outer.isEmpty()) line(outer);
            if (primary == null && !implicitRecord) {
                for (var f : fields) {
                    var init = f.getInitializer();
                    if (init != null && secondary && inner(owner)) throw error(f, "Inner field initializer precedes outer assignment");
                    annotations(f.getModifiers());
                    String declaration = field(f);
                    if (init != null) declaration += " = " + assigned(symbol(f), init);
                    else if (!f.getModifiers().getFlags().contains(FINAL)) declaration += " = " + zeroValue(f);
                    line(declaration);
                }
            }
            if (record) emitRecordAccessors(cls, methods);
            boolean emitted = (!fields.isEmpty() && primary == null) || !statics.isEmpty();
            var shared = new ArrayList<Tree>();
            if (!template.isEmpty()) shared.addAll(statics);
            for (var method : methods) {
                if (method == primary) continue;
                if (!template.isEmpty() && symbol(method).getModifiers().contains(STATIC)) {
                    shared.add(method);
                    continue;
                }
                if (emitted) body.append('\n');
                emitMethod(method);
                emitted = true;
            }
            depth--;
            line("}");
            emitStaticOwner(cls, shared);
        }

        // Fold a constructor only when argument order and field identity are unchanged.
        private boolean isPrimary(MethodTree ctor, List<VariableTree> fields) {
            if (fields.isEmpty() || !ctor.getModifiers().getFlags().equals(Set.of(PUBLIC)) || !ctor.getModifiers().getAnnotations().isEmpty()
                || !ctor.getThrows().isEmpty() || !ctor.getTypeParameters().isEmpty() || ctor.getParameters().size() != fields.size()) return false;
            var statements = ctor.getBody().getStatements();
            if (statements.size() != fields.size() + 1 || !superCall(statements.get(0))) return false;
            for (int i = 0; i < fields.size(); ++i) {
                var f = fields.get(i);
                var p = ctor.getParameters().get(i);
                if (!f.getModifiers().getAnnotations().isEmpty() || !f.getModifiers().getFlags().contains(FINAL) || f.getInitializer() != null || !p.getModifiers().getAnnotations().isEmpty()
                    || !p.getName().equals(f.getName()) || !symbol(p).asType().equals(symbol(f).asType())) return false;
                if (!(statements.get(i + 1) instanceof ExpressionStatementTree st) || !(st.getExpression() instanceof AssignmentTree a)
                    || !(a.getVariable() instanceof MemberSelectTree lhs) || !lhs.getExpression().toString().equals("this")
                    || !symbol(f).equals(symbol(lhs)) || !symbol(p).equals(symbol(a.getExpression()))) return false;
            }
            return true;
        }

        private boolean superCall(StatementTree tree) {
            return tree instanceof ExpressionStatementTree st && st.getExpression() instanceof MethodInvocationTree call
                && call.getMethodSelect().toString().equals("super") && call.getArguments().isEmpty();
        }

        private void emitMethod(MethodTree method) {
            var executable = (ExecutableElement) symbol(method);
            owner = (TypeElement) executable.getEnclosingElement();
            annotations(method.getModifiers());
            checkModifiers(method, method.getModifiers(), PUBLIC, PRIVATE, PROTECTED, STATIC, FINAL, ABSTRACT, DEFAULT);
            var flags = executable.getModifiers();
            if (method.getBody() == null && !flags.contains(ABSTRACT)) throw error(method, "Unsupported method signature");
            // Jvav infers the exception effect from the translated body.
            if (!executable.getThrownTypes().isEmpty())
                line("// Java throws " + executable.getThrownTypes().stream().map(Object::toString).collect(Collectors.joining(", ")));
            boolean ctor = method.getReturnType() == null;
            boolean compact = ctor && elements.isCompactConstructor(executable);
            boolean main = method.getName().contentEquals("main") && flags.containsAll(Set.of(PUBLIC, STATIC))
                && type(method.getReturnType()).getKind() == TypeKind.VOID && method.getParameters().size() == 1
                && symbol(method.getParameters().get(0)).asType().toString().equals("java.lang.String[]");
            if (main) {
                if (entry != null) throw error(method, "Multiple main methods");
                if (!method.getParameters().getFirst().getModifiers().getAnnotations().isEmpty())
                    throw error(method, "Cannot erase annotated main arguments");
                entry = method;
                argsParameter = symbol(method.getParameters().getFirst());
            }
            if (!executable.getTypeParameters().isEmpty() && (ctor || flags.contains(ABSTRACT) || overrides(executable)))
                throw error(method, "Unsupported generic constructor or virtual method");
            var captures = new Captures();
            String template = parameters(method, executable.getTypeParameters());
            var params = new StringJoiner(", ", "(", ")");
            if (ctor && owner.getKind() == ElementKind.ENUM) params.add("j_ordinal: int").add("j_name: string");
            if (ctor && inner(owner)) params.add("j_outer: " + typeName(method, owner.getEnclosingElement().asType()));
            String dispatch = dispatch(executable);
            boolean fixed = ctor || flags.contains(ABSTRACT) || dispatch.contains("override");
            if (!main) for (var p : method.getParameters()) {
                checkModifiers(p, p.getModifiers(), FINAL);
                String annotations = p.getModifiers().getAnnotations().stream().map(a -> annotation(a) + " ").collect(Collectors.joining());
                var input = symbol(p).asType();
                boolean view = input instanceof DeclaredType declared && projected(declared) && sourceType(declared.asElement())
                    && (dispatch.equals("virtual ") || (owner.getKind() == ElementKind.INTERFACE && !flags.contains(STATIC)));
                boolean useDeclaredType = view || (fixed && (needsInference(input) || range(input) || stream(input)));
                if (!useDeclaredType && needsInference(input)) capturedParameters.add(symbol(p));
                String parameter = useDeclaredType ? typeName(p, input) : captures.parameter(p);
                params.add(annotations + (compact ? "j_arg_" : "") + name(p, p.getName()) + ": " + declaredType(symbol(p), parameter));
            }
            if (!captures.names.isEmpty()) {
                if (ctor || flags.contains(ABSTRACT) || overrides(executable))
                    throw error(method, "Unsupported wildcard constructor or virtual method");
                if (dispatch.equals("virtual ")) dispatch = "";
                template = (template.isEmpty() ? "<" : template.substring(0, template.length() - 1) + ", ") + String.join(", ", captures.names) + ">";
            }
            String signature = visibility(flags) + dispatch + (ctor ? className(method, owner) : "fun " + name(method, method.getName())) + template + params;
            if (!ctor && type(method.getReturnType()).getKind() != TypeKind.VOID) {
                TypeMirror result = type(method.getReturnType());
                var ret = dispatch.isEmpty() || flags.contains(STATIC) ? singleReturn(method) : null;
                if (ret != null) result = specialization(result, ret.getExpression());
                boolean infer = ret != null && !nullable.contains(executable) && (stream(result) || needsInference(result));
                if (infer && !stream(result)) {
                    // Check the referenced declarations even when the concrete
                    // existential witness only becomes known at instantiation.
                    typeName(method, result, new Captures());
                } else if (!infer) signature += ": " + declaredType(executable, typeName(method, result));
            }
            if (!captures.constraints.isEmpty()) signature += " where " + String.join(" && ", captures.constraints);
            if (method.getBody() == null) {
                line(signature);
                return;
            }
            var statements = method.getBody().getStatements();
            // Delegation arguments refer to the original parameters. The copies
            // only exist after the delegated constructor has returned.
            copiedParameters.clear();
            boolean delegated = false;
            if (ctor && !statements.isEmpty() && statements.getFirst() instanceof ExpressionStatementTree st
                && st.getExpression() instanceof MethodInvocationTree call && symbol(call).getKind() == ElementKind.CONSTRUCTOR) {
                if (!(call.getMethodSelect() instanceof IdentifierTree id)) throw error(call, "Qualified constructor delegation");
                delegated = id.getName().contentEquals("this");
                if (delegated || hasBase(owner)) {
                    String arguments = args(call, (ExecutableElement) symbol(call), call.getArguments());
                    String hidden = inner(owner) ? "j_outer" : owner.getKind() == ElementKind.ENUM ? "j_ordinal, j_name" : "";
                    if (delegated && !hidden.isEmpty())
                        arguments = "(" + hidden + (call.getArguments().isEmpty() ? "" : ", ") + arguments.substring(1);
                    signature += (delegated ? " : this" : " : super") + arguments;
                }
                statements = statements.subList(1, statements.size());
            }
            if (!ctor && statements.size() == 1 && statements.get(0) instanceof ReturnTree ret && ret.getExpression() != null) {
                var copies = new StringBuilder();
                for (var p : method.getParameters()) if (reassigned.contains(symbol(p))) copies.append(copyParameter(p)).append("; ");
                var result = assigned(executable, ret.getExpression());
                line(signature + " = " + (copies.isEmpty() ? result : "do { " + copies + result + " }"));
                return;
            }
            line(signature + " {");
            depth++;
            if (ctor && !delegated && inner(owner)) line("this.j_outer = j_outer");
            if (ctor && !delegated && owner.getKind() == ElementKind.ENUM) {
                line("this.j_ordinal = j_ordinal");
                line("this.j_name = j_name");
            }
            // A compact record constructor can normalize its arguments before
            // Java assigns them to the final component fields.
            if (compact) {
                for (var p : method.getParameters()) line("var " + binding(p) + " = j_arg_" + name(p, p.getName()));
            } else if (!main) {
                for (var p : method.getParameters()) if (reassigned.contains(symbol(p))) line(copyParameter(p));
            }
            for (var st : statements) statement(st);
            if (compact) {
                for (var component : owner.getRecordComponents()) {
                    String id = name(method, component.getSimpleName());
                    line("this.j_component_" + id + " = " + id);
                }
            }
            depth--;
            line("}");
        }

        private String copyParameter(VariableTree parameter) {
            String id = name(parameter, parameter.getName());
            copiedParameters.add(symbol(parameter));
            return "var j_local_" + id + " = " + id;
        }

        private void block(String header, StatementTree st) {
            conditionalBlock(header, "", st);
        }

        private String local(VariableTree var) {
            checkModifiers(var, var.getModifiers(), FINAL);
            for (var annotation : var.getModifiers().getAnnotations()) line("// " + annotation.toString().replace("\n", " ").replace("\r", " "));
            if (var.getInitializer() == null) {
                // javac has checked definite assignment, including blank finals.
                // Never manufacture a default object or invoke its constructor.
                var variable = symbol(var);
                if (variable.asType().getKind().isPrimitive()) return "var " + binding(var) + " = " + zeroValue(var);
                String storage = variableType(var);
                if (!storage.endsWith("?")) delayed.add(variable);
                return "var " + name(var, var.getName()) + ": " + (storage.endsWith("?") ? storage : optionalType(storage)) + " = null";
            }
            var init = var.getInitializer();
            if (slice(init)) slices.add(symbol(var));
            var declared = symbol(var).asType();
            var concrete = specialization(declared, init);
            if (!nullable.contains(symbol(var)) && concrete != declared) {
                String kind = var.getModifiers().getFlags().contains(FINAL) ? "val " : "var ";
                return kind + name(var, var.getName()) + ": " + typeName(var, concrete) + " = " + expr(init);
            }
            boolean infer = !nullable.contains(symbol(var)) && (stream(declared) || range(declared)
                || ((init instanceof NewClassTree || init instanceof MethodInvocationTree) && declared.equals(type(init))));
            return (var.getModifiers().getFlags().contains(FINAL) ? "val " : "var ") + (infer ? name(var, var.getName()) : binding(var)) + " = " + assigned(symbol(var), init);
        }

        private void statement(StatementTree st) {
            switch (st) {
                case VariableTree var -> line(local(var));
                case ThrowTree raised -> raise(raised);
                case TryTree attempt -> handlers(attempt);
                case BlockTree statements -> block("", statements);
                case ReturnTree ret -> {
                    var path = paths.get(ret).getParentPath();
                    while (!(path.getLeaf() instanceof MethodTree || path.getLeaf() instanceof LambdaExpressionTree)) path = path.getParentPath();
                    transfer(ret, ret.getExpression() == null ? null : assigned(trees.getElement(path), ret.getExpression()));
                }
                case ExpressionStatementTree action -> line(action(action.getExpression()));
                case IfTree cond -> {
                    var test = ungroup(cond.getCondition());
                    if (test instanceof InstanceOfTree check && check.getPattern() instanceof DeconstructionPatternTree)
                        patternBranch(cond, check);
                    else if (bindingTest(test, true) instanceof InstanceOfTree check && check.getPattern() instanceof DeconstructionPatternTree
                        && cond.getElseStatement() == null && exits(cond.getThenStatement()) && paths.get(cond).getParentPath().getLeaf() instanceof BlockTree)
                        patternGuard(cond, check);
                    else conditionalBranch(cond);
                }
                case SwitchTree selection -> line(selection(selection.getExpression(), selection.getCases(), false));
                case WhileLoopTree loop -> {
                    var plan = condition(loop.getCondition());
                    if (!plan.declarations().isEmpty()) line(plan.declarations().stripTrailing());
                    conditionalBlock("while (" + plan.test() + ")", plan.bindingsFor(true), loop.getStatement());
                    if (!plan.bindingsFor(false).isEmpty()) line(plan.bindingsFor(false).stripTrailing());
                }
                case EnhancedForLoopTree loop -> {
                    var item = loop.getVariable();
                    var source = type(loop.getExpression());
                    boolean path = javaType(source, PATH);
                    if ((!path && source.getKind() != TypeKind.ARRAY && collection(source).isEmpty() && !range(source)) || !item.getModifiers().getAnnotations().isEmpty())
                        throw error(loop, "Unsupported enhanced for source or binding");
                    String id = name(item, item.getName());
                    boolean copy = reassigned.contains(symbol(item));
                    String input = expr(loop.getExpression());
                    if (path) {
                        adapters.add("j_path.jvav");
                        input = "j_path.names(" + input + ")";
                    }
                    conditionalBlock("for (" + (copy ? "j_item_" : "") + id + " in " + input + ")", copy ? "var " + id + " = j_item_" + id : "", loop.getStatement());
                }
                case ForLoopTree loop -> {
                    if (loop.getInitializer().size() != 1 || !(loop.getInitializer().get(0) instanceof VariableTree init)
                        || loop.getCondition() == null || loop.getUpdate().size() != 1)
                        throw error(st, "Expected a single counter, condition and update");
                    block("for (" + local(init) + "; " + expr(loop.getCondition()) + "; " + action(loop.getUpdate().get(0).getExpression()) + ")", loop.getStatement());
                }
                case BreakTree jump when jump.getLabel() == null -> {
                    for (var path = paths.get(jump).getParentPath(); path != null; path = path.getParentPath()) {
                        var outer = path.getLeaf();
                        if (outer instanceof SwitchTree) throw error(jump, "Unsupported switch break");
                        if (outer instanceof WhileLoopTree || outer instanceof ForLoopTree || outer instanceof EnhancedForLoopTree) break;
                    }
                    transfer(jump, null);
                }
                case ContinueTree jump when jump.getLabel() == null -> transfer(jump, null);
                default -> throw error(st, "Unsupported statement " + st.getKind());
            }
        }

        private void raise(ThrowTree raised) {
            var value = raised.getExpression();
            if (value instanceof IdentifierTree id && symbol(id).getKind() == ElementKind.EXCEPTION_PARAMETER) {
                line("throw " + name(id, id.getName()));
                return;
            }
            if (!(value instanceof NewClassTree creation)) throw error(raised, "Unsupported exception construction");
            line(exceptionCode(creation));
        }

        private String exceptionCode(NewClassTree creation) {
            String prefix = exceptionMessage(creation);
            var cls = (TypeElement) ((DeclaredType) type(creation)).asElement();
            return prefix + "throw j_java_errors.code." + ExceptionCodes.code(cls);
        }

        private String exceptionMessage(NewClassTree creation) {
            if (creation.getClassBody() != null
                || !(type(creation) instanceof DeclaredType declared) || !(declared.asElement() instanceof TypeElement cls)
                || !ExceptionCodes.supported(cls)) throw error(creation, "Unsupported exception construction");
            String prefix = "";
            var arguments = creation.getArguments();
            if (!arguments.isEmpty()) {
                if (arguments.size() != 1 || !type(arguments.getFirst()).toString().equals("java.lang.String"))
                    throw error(creation, "Unsupported exception payload");
                // Evaluate a computed message even though the Jvav error code cannot store it.
                var message = arguments.getFirst();
                prefix = "discard " + optionalValue(message) + "; ";
            }
            return prefix;
        }

        // A Java return expression is evaluated before cleanup. The separate
        // transfer enum crosses the resource guards but never a Java catch.
        private final class Cleanup {
            final TryTree attempt;
            final String slot;
            final Map<String, StatementTree> exits = new LinkedHashMap<>();
            String resultType;
            boolean optional;

            Cleanup(TryTree attempt) {
                this.attempt = attempt;
                slot = "j_result_" + trees.getSourcePositions().getStartPosition(attempt);
            }
        }

        private final Deque<Cleanup> cleanups = new ArrayDeque<>();

        private void transfer(StatementTree exit, String value) {
            String action = switch (exit.getKind()) {
                case RETURN -> "return";
                case BREAK -> "break";
                case CONTINUE -> "continue";
                default -> throw error(exit, "Unsupported control transfer");
            };
            var path = paths.get(exit);
            var cleanup = cleanups.peek();
            while (cleanup != null && path != null && path.getLeaf() != cleanup.attempt) {
                var node = path.getLeaf();
                if (node instanceof MethodTree || node instanceof LambdaExpressionTree
                    || (!(exit instanceof ReturnTree) && (node instanceof WhileLoopTree || node instanceof ForLoopTree || node instanceof EnhancedForLoopTree))) {
                    cleanup = null;
                    break;
                }
                path = path.getParentPath();
            }
            if (cleanup == null || path == null) {
                line(action + (value == null ? "" : " " + value));
                return;
            }
            String kind = action.equals("continue") ? "continuing" : action + "ing";
            cleanup.exits.putIfAbsent(kind, exit);
            if (value != null) {
                while (!(path.getLeaf() instanceof MethodTree || path.getLeaf() instanceof LambdaExpressionTree)) path = path.getParentPath();
                if (!(path.getLeaf() instanceof MethodTree method)) throw error(exit, "Resource return inside lambda");
                var declaration = (ExecutableElement) symbol(method);
                cleanup.resultType = optionalType(typeName(method, declaration.getReturnType()));
                cleanup.optional = nullable.contains(declaration);
                line(cleanup.slot + " = " + value);
            }
            line("throw j_cleanup.transfer." + kind);
        }

        private void handlers(TryTree attempt) {
            if (attempt.getResources().isEmpty() && attempt.getFinallyBlock() == null) {
                protectedBody(attempt);
                return;
            }
            needsCleanup = true;
            var scope = new Cleanup(attempt);
            int saved = depth;
            int start = body.length();
            String code;
            cleanups.push(scope);
            try {
                depth += 2;
                protectedBody(attempt);
                code = body.substring(start);
            } finally {
                depth = saved;
                body.setLength(start);
                cleanups.pop();
            }
            line("{");
            depth++;
            if (scope.resultType != null) line("var " + scope.slot + ": " + scope.resultType + " = null");
            var last = attempt.getFinallyBlock();
            boolean wrap = last != null || !scope.exits.isEmpty();
            if (wrap) line("try {");
            body.append(code);
            if (wrap) line("}");
            for (var entry : scope.exits.entrySet()) {
                line("catch (j_cleanup.transfer." + entry.getKey() + ") {");
                depth++;
                if (last != null) block("", last);
                String result = entry.getValue() instanceof ReturnTree ret && ret.getExpression() != null
                    ? scope.slot + (scope.optional ? "" : "!!") : null;
                transfer(entry.getValue(), result);
                depth--;
                line("}");
            }
            if (last != null) {
                if (!exceptions.codes.isEmpty()) {
                    line("catch (j_pending: j_java_errors.code) {");
                    depth++;
                    block("", last);
                    line("throw j_pending");
                    depth--;
                    line("}");
                }
                // Jvav has no untyped rethrow. Preserve cleanup even for
                // implicit checks that carry no Java exception code.
                line("catch {");
                depth++;
                block("", last);
                line("throw j_cleanup.failure.native_error");
                depth--;
                line("}");
                block("", last);
            }
            depth--;
            line("}");
        }

        private void protectedBody(TryTree attempt) {
            if (attempt.getResources().isEmpty()) block(attempt.getCatches().isEmpty() ? "" : "try", attempt.getBlock());
            else {
                line(attempt.getCatches().isEmpty() ? "{" : "try {");
                depth++;
                resource(attempt, 0);
                depth--;
                line("}");
            }
            var handled = new HashSet<String>();
            for (var handler : attempt.getCatches()) {
                var parameter = handler.getParameter();
                var caught = symbol(parameter).asType();
                var alternatives = caught instanceof javax.lang.model.type.UnionType union ? union.getAlternatives() : List.of(caught);
                for (var alternative : alternatives) {
                    if (!(alternative instanceof DeclaredType declared) || !ExceptionCodes.supported((TypeElement) declared.asElement()))
                        throw error(parameter, "Unsupported catch type");
                }
                boolean emitted = false;
                for (var entry : exceptions.codes.entrySet()) {
                    if (handled.contains(entry.getKey()) || alternatives.stream().noneMatch(t -> mirrors.isSubtype(entry.getValue().asType(), t))) continue;
                    handled.add(entry.getKey());
                    emitted = true;
                    String code = "j_java_errors.code." + entry.getKey();
                    line("catch (" + code + ") {");
                    depth++;
                    if (!parameter.getName().isEmpty()) line("val " + name(parameter, parameter.getName()) + " = " + code);
                    handler.getBlock().getStatements().forEach(this::statement);
                    depth--;
                    line("}");
                }
                if (!emitted) throw error(parameter, "Unmapped catch type");
            }
        }

        private void resource(TryTree attempt, int index) {
            if (index == attempt.getResources().size()) {
                attempt.getBlock().getStatements().forEach(this::statement);
                return;
            }
            var resource = attempt.getResources().get(index);
            String value;
            TypeMirror type;
            if (resource instanceof VariableTree declaration) {
                type = symbol(declaration).asType();
                line(local(declaration));
                value = name(declaration, declaration.getName());
            } else {
                type = type(resource);
                value = optionalValue((ExpressionTree) resource);
            }
            String guard = "j_guard_" + trees.getSourcePositions().getStartPosition(resource);
            line("val " + guard + " = j_cleanup.resource<" + typeName(resource, type) + ">(" + value + ")");
            line("try {");
            depth++;
            resource(attempt, index + 1);
            depth--;
            line("} catch (j_jump: j_cleanup.transfer) {");
            depth++;
            line(guard + ".finish()");
            line("throw j_jump");
            depth--;
            line("}");
            line(guard + ".finish()");
        }

        private record Pattern(String test, String bindings) {}

        private ExpressionTree ungroup(ExpressionTree expression) {
            while (expression instanceof ParenthesizedTree group) expression = group.getExpression();
            return expression;
        }

        private void flattenCondition(ExpressionTree expression, Tree.Kind kind, List<ExpressionTree> terms) {
            var inner = ungroup(expression);
            if (inner instanceof BinaryTree binary && binary.getKind() == kind) {
                flattenCondition(binary.getLeftOperand(), kind, terms);
                flattenCondition(binary.getRightOperand(), kind, terms);
            } else terms.add(inner);
        }

        private InstanceOfTree bindingTest(ExpressionTree term, boolean negative) {
            if (negative) {
                if (!(term instanceof UnaryTree unary) || unary.getKind() != Tree.Kind.LOGICAL_COMPLEMENT) return null;
                term = ungroup(unary.getExpression());
            }
            return term instanceof InstanceOfTree check && check.getPattern() != null ? check : null;
        }

        // Store each successful conversion for the branch. Later operands are
        // evaluated only when all earlier patterns have matched.
        private record Condition(String declarations, String test, String bindings, boolean negative) {
            String bindingsFor(boolean truth) { return truth != negative ? bindings : ""; }
            String expression() { return declarations.isEmpty() ? test : "do { " + declarations + test + " }"; }
        }

        private Condition condition(ExpressionTree expression) {
            var root = ungroup(expression);
            if (root instanceof UnaryTree negation && root.getKind() == Tree.Kind.LOGICAL_COMPLEMENT
                && ungroup(negation.getExpression()) instanceof BinaryTree inner
                && (inner.getKind() == Tree.Kind.CONDITIONAL_AND || inner.getKind() == Tree.Kind.CONDITIONAL_OR)) {
                var plan = condition(inner);
                return new Condition(plan.declarations(), "!(" + plan.test() + ")", plan.bindings(), !plan.negative());
            }
            boolean negative = root.getKind() == Tree.Kind.CONDITIONAL_OR || root.getKind() == Tree.Kind.LOGICAL_COMPLEMENT;
            var terms = new ArrayList<ExpressionTree>();
            flattenCondition(root, negative ? Tree.Kind.CONDITIONAL_OR : Tree.Kind.CONDITIONAL_AND, terms);
            var declarations = new StringBuilder();
            var bindings = new StringBuilder();
            var test = new StringJoiner(negative ? " || " : " && ");
            for (var term : terms) {
                var check = bindingTest(term, negative);
                String visible = bindings.toString();
                String value;
                if (check != null && check.getPattern() instanceof BindingPatternTree binding) {
                    var input = check.getExpression();
                    var variable = binding.getVariable();
                    var result = symbol(variable).asType();
                    if (!hierarchyType(type(input)) || !hierarchyType(result)) throw error(check, "Unsupported pattern type");
                    String target = typeName(check, result);
                    String slot = "j_pattern_" + trees.getSourcePositions().getStartPosition(check);
                    declarations.append("var ").append(slot).append(": ").append(target).append("? = null; ");
                    String converted = nullableValue(input)
                        ? "do { val j_input = " + optionalValue(input) + "; j_input.has_value ? (j_input!! as? " + target + ") : null }"
                        : "(" + expr(input) + ") as? " + target;
                    value = "do { " + slot + " = " + converted + "; " + (negative ? "!" : "") + slot + ".has_value }";
                    if (!variable.getName().isEmpty()) bindings.append("var ").append(name(variable, variable.getName())).append(" = ").append(slot).append("!!; ");
                } else {
                    if (check != null && terms.size() > 1) throw error(check, "Unsupported guarded record pattern");
                    value = expr(term);
                }
                test.add(visible.isEmpty() ? "(" + value + ")" : "do { " + visible + value + " }");
            }
            return new Condition(declarations.toString(), test.toString(), bindings.toString(), negative);
        }

        private void conditionalBlock(String header, String bindings, StatementTree statement) {
            line(header + " {");
            depth++;
            if (!bindings.isEmpty()) line(bindings.stripTrailing());
            if (statement instanceof BlockTree block) block.getStatements().forEach(this::statement);
            else statement(statement);
            depth--;
            line("}");
        }

        private void conditionalBranch(IfTree branch) {
            var plan = condition(branch.getCondition());
            if (!plan.declarations().isEmpty()) line(plan.declarations().stripTrailing());
            conditionalBlock("if (" + plan.test() + ")", plan.bindingsFor(true), branch.getThenStatement());
            if (branch.getElseStatement() != null) conditionalBlock("else", plan.bindingsFor(false), branch.getElseStatement());
            if (!plan.bindings().isEmpty() && paths.get(branch).getParentPath().getLeaf() instanceof BlockTree) {
                var failure = plan.negative() ? branch.getThenStatement() : branch.getElseStatement();
                if (failure != null && exits(failure)) line(plan.bindings().stripTrailing());
            }
        }

        private String conditionalValue(ConditionalExpressionTree choice) {
            var plan = condition(choice.getCondition());
            String yes = expr(choice.getTrueExpression());
            String no = expr(choice.getFalseExpression());
            if (plan.bindings().isEmpty()) return "(" + plan.expression() + " ? " + yes + " : " + no + ")";
            if (plan.negative()) no = "do { " + plan.bindings() + no + " }";
            else yes = "do { " + plan.bindings() + yes + " }";
            return "do { " + plan.declarations() + "(" + plan.test() + ") ? " + yes + " : " + no + " }";
        }

        // Guards use a fresh scope. Repeating a cast is safe after the type
        // test, but never evaluate a record accessor twice to check a guard.
        private Pattern pattern(Tree site, TypeMirror input, PatternTree pattern, boolean optional, ExpressionTree guard) {
            return pattern(site, input, pattern, optional, guard, "");
        }

        private Pattern pattern(Tree site, TypeMirror input, PatternTree pattern, boolean optional, ExpressionTree guard, String suffix) {
            if (!hierarchyType(input)) throw error(site, "Unsupported pattern subject");
            String subject = "j_subject" + suffix;
            String value = optional ? subject + "!!" : subject;
            String prefix = optional ? subject + ".has_value && " : "";
            String target;
            var bindings = new StringBuilder();
            if (pattern instanceof BindingPatternTree binding) {
                var variable = binding.getVariable();
                if (!hierarchyType(symbol(variable).asType())) throw error(site, "Unsupported pattern type");
                target = typeName(site, symbol(variable).asType());
                if (!variable.getName().isEmpty())
                    bindings.append("var ").append(name(variable, variable.getName())).append(" = ").append(value).append(" as ").append(target).append("; ");
            } else if (pattern instanceof DeconstructionPatternTree record) {
                if (guard != null || !(type(record.getDeconstructor()) instanceof DeclaredType declared)
                    || !hierarchyType(declared) || declared.asElement().getKind() != ElementKind.RECORD)
                    throw error(site, "Unsupported record pattern");
                var cls = (TypeElement) declared.asElement();
                target = typeName(site, declared);
                bindings.append("val j_record").append(suffix).append(" = ").append(value).append(" as ").append(target).append("; ");
                for (int i = 0; i < record.getNestedPatterns().size(); ++i) {
                    var nested = record.getNestedPatterns().get(i);
                    var component = cls.getRecordComponents().get(i);
                    String read = "j_record" + suffix + "." + name(site, component.getSimpleName()) + "()";
                    if (nested instanceof BindingPatternTree binding) {
                        var variable = binding.getVariable();
                        if (!mirrors.isSameType(symbol(variable).asType(), component.asType()))
                            throw error(nested, "Narrowing record component pattern");
                        if (!variable.getName().isEmpty()) {
                            bindings.append("var ").append(name(variable, variable.getName())).append(" = ").append(read).append("; ");
                            continue;
                        }
                    } else if (!(nested instanceof AnyPatternTree)) throw error(nested, "Nested record pattern");
                    bindings.append("discard ").append(read).append("; ");
                }
            } else throw error(site, "Unsupported pattern");
            String test = prefix + value + " is " + target;
            if (guard != null) test += " && do { " + bindings + expr(guard) + " }";
            return new Pattern(test, bindings.toString());
        }

        private boolean exits(StatementTree statement) {
            if (statement instanceof BlockTree block) return !block.getStatements().isEmpty() && exits(block.getStatements().getLast());
            return statement instanceof ReturnTree || statement instanceof ThrowTree || statement instanceof ContinueTree || statement instanceof BreakTree;
        }

        private void patternGuard(IfTree branch, InstanceOfTree check) {
            var input = check.getExpression();
            String suffix = "_" + trees.getSourcePositions().getStartPosition(branch);
            String subject = "j_subject" + suffix;
            var plan = pattern(check, type(input), check.getPattern(), nullableValue(input), null, suffix);
            line("val " + subject + " = " + optionalValue(input));
            block("if (!(" + plan.test() + "))", branch.getThenStatement());
            if (!plan.bindings().isEmpty()) line(plan.bindings().stripTrailing());
        }

        private void patternBranch(IfTree branch, InstanceOfTree check) {
            var input = check.getExpression();
            var plan = pattern(check, type(input), check.getPattern(), nullableValue(input), null);
            line("{");
            depth++;
            line("val j_subject = " + optionalValue(input));
            line("if (" + plan.test() + ") {");
            depth++;
            if (!plan.bindings().isEmpty()) line(plan.bindings().stripTrailing());
            if (branch.getThenStatement() instanceof BlockTree block) block.getStatements().forEach(this::statement);
            else statement(branch.getThenStatement());
            depth--;
            line("}");
            if (branch.getElseStatement() != null) block("else", branch.getElseStatement());
            depth--;
            line("}");
        }

        private String patternChoice(ConditionalExpressionTree choice, InstanceOfTree check) {
            var input = check.getExpression();
            var plan = pattern(check, type(input), check.getPattern(), nullableValue(input), null);
            return "do { val j_subject = " + optionalValue(input) + "; " + plan.test() + " ? do { " + plan.bindings()
                + expr(choice.getTrueExpression()) + " } : " + expr(choice.getFalseExpression()) + " }";
        }

        private String localUpdate(ExpressionTree update, ExpressionTree target, boolean previous) {
            if (!(ungroup(target) instanceof IdentifierTree id)
                || !Set.of(ElementKind.LOCAL_VARIABLE, ElementKind.PARAMETER, ElementKind.BINDING_VARIABLE).contains(symbol(id).getKind()))
                throw error(update, "Unsupported update expression target");
            String read = nullable.contains(symbol(id)) ? optionalValue(id) : expr(id);
            return "do { " + (previous ? "val j_previous = " + read + "; " : "") + action(update) + "; " + (previous ? "j_previous" : read) + " }";
        }

        private String action(ExpressionTree tree) {
            if (tree instanceof NewClassTree creation) return "discard " + expr(creation);
            if (tree instanceof MethodInvocationTree call) {
                boolean discard = type(call).getKind() != TypeKind.VOID;
                return (discard ? "discard " : "") + invoke(call, true);
            }
            ExpressionTree target;
            String op;
            String value;
            if (tree instanceof AssignmentTree a) {
                target = a.getVariable();
                op = "";
                value = assigned(symbol(target), a.getExpression());
            } else if (tree instanceof CompoundAssignmentTree a) {
                target = a.getVariable();
                op = operator(a);
                value = expr(a.getExpression());
            } else if (tree instanceof UnaryTree u) {
                target = u.getExpression();
                op = switch (u.getKind()) {
                    case POSTFIX_INCREMENT, PREFIX_INCREMENT -> "+";
                    case POSTFIX_DECREMENT, PREFIX_DECREMENT -> "-";
                    default -> throw error(u, "Unsupported update");
                };
                value = "1";
            } else throw error(tree, "Unsupported action " + tree.getKind());
            target = ungroup(target);
            if (target instanceof ArrayAccessTree) return expr(target) + " " + op + "= " + value;
            if (!(target instanceof IdentifierTree || target instanceof MemberSelectTree)) throw error(target, "Unsupported assignment target");
            var variable = symbol(target);
            if (variable.getKind() == ElementKind.PARAMETER && !copiedParameters.contains(variable)
                && !elements.isCompactConstructor((ExecutableElement) variable.getEnclosingElement()))
                throw error(target, "Parameter assignment before constructor delegation");
            String lhs = rawExpression(target);
            if (!op.isEmpty() && (delayed.contains(variable) || nullable.contains(variable))) {
                if (!(target instanceof IdentifierTree)) throw error(target, "Nullable compound field update");
                value = expr(target) + " " + op + " (" + value + ")";
                op = "";
            }
            if (variable.getModifiers().contains(STATIC) && !sameFile(variable)) {
                var cls = (TypeElement) variable.getEnclosingElement();
                if (!op.isEmpty()) value = lhs + " " + op + " (" + value + ")";
                return staticOwner(target, cls) + ".j_set_" + name(target, variable.getSimpleName()) + "(" + value + ")";
            }
            return lhs + " " + op + "= " + value;
        }

        private boolean sameFile(Element field) {
            var path = trees.getPath(field);
            return path != null && path.getCompilationUnit() == unit;
        }

        private String staticField(ExpressionTree site, VariableElement field) {
            if (site instanceof MemberSelectTree access && !(symbol(access.getExpression()) instanceof TypeElement))
                throw error(site, "Static field through an instance");
            if (field.getKind() == ElementKind.ENUM_CONSTANT && plainEnum((TypeElement) field.getEnclosingElement()))
                return className(site, (TypeElement) field.getEnclosingElement()) + "." + name(site, field.getSimpleName());
            if (sameFile(field)) return storage(site, field);
            var cls = (TypeElement) field.getEnclosingElement();
            return staticOwner(site, cls) + ".j_get_" + name(site, field.getSimpleName()) + "()";
        }

        private String operator(ExpressionTree tree) {
            return switch (tree.getKind()) {
                case PLUS, PLUS_ASSIGNMENT -> {
                    if (!type(tree).getKind().isPrimitive()) throw error(tree, "String concatenation needs an explicit conversion");
                    yield "+";
                }
                case MINUS, MINUS_ASSIGNMENT -> "-";
                case MULTIPLY, MULTIPLY_ASSIGNMENT -> "*";
                case DIVIDE, DIVIDE_ASSIGNMENT -> "/";
                case REMAINDER, REMAINDER_ASSIGNMENT -> "%";
                case LESS_THAN -> "<";
                case LESS_THAN_EQUAL -> "<=";
                case GREATER_THAN -> ">";
                case GREATER_THAN_EQUAL -> ">=";
                case EQUAL_TO, NOT_EQUAL_TO -> {
                    var binary = (BinaryTree) tree;
                    var left = type(binary.getLeftOperand());
                    var right = type(binary.getRightOperand());
                    if (!left.getKind().isPrimitive() || !right.getKind().isPrimitive()) {
                        if (!(left instanceof DeclaredType declared) || !mirrors.isSameType(left, right)
                            || !sourceType(declared.asElement()) || declared.asElement().getKind().isInterface())
                            throw error(tree, "Object identity comparison is unsupported");
                    }
                    yield tree.getKind() == Tree.Kind.EQUAL_TO ? "==" : "!=";
                }
                case CONDITIONAL_AND -> "&&";
                case CONDITIONAL_OR -> "||";
                case LOGICAL_COMPLEMENT -> "!";
                case UNARY_MINUS -> "-";
                case UNARY_PLUS -> "+";
                case BITWISE_COMPLEMENT -> "~";
                case AND, AND_ASSIGNMENT -> "&";
                case OR, OR_ASSIGNMENT -> "|";
                case XOR, XOR_ASSIGNMENT -> "^";
                case LEFT_SHIFT, LEFT_SHIFT_ASSIGNMENT -> "<<";
                case RIGHT_SHIFT, RIGHT_SHIFT_ASSIGNMENT -> ">>";
                default -> throw error(tree, "Unsupported operator " + tree.getKind());
            };
        }

        private String args(ExpressionTree site, ExecutableElement method, List<? extends ExpressionTree> values) {
            return "(" + String.join(", ", argumentValues(site, method, values)) + ")";
        }

        private List<String> argumentValues(ExpressionTree site, ExecutableElement method, List<? extends ExpressionTree> values) {
            var join = new ArrayList<String>();
            int fixed = method.getParameters().size() - (method.isVarArgs() ? 1 : 0);
            for (int i = 0; i < fixed; i++) {
                var input = values.get(i);
                var expected = method.getParameters().get(i).asType();
                var value = assigned(method.getParameters().get(i), input);
                if (expected.getKind().isPrimitive() && type(input).getKind() != expected.getKind())
                    value = "(" + value + ") as " + typeName(input, expected);
                join.add(value);
            }
            if (method.isVarArgs()) {
                TypeMirror packed = method.getParameters().getLast().asType();
                if (site instanceof MethodInvocationTree call
                    && type(call.getMethodSelect()) instanceof ExecutableType selected)
                    packed = selected.getParameterTypes().getLast();
                if (values.size() == fixed + 1 && mirrors.isAssignable(type(values.getLast()), packed))
                    join.add(expr(values.getLast()));
                else {
                    if (packed instanceof ArrayType a && a.getComponentType() instanceof TypeVariable v
                        && v.asElement().getEnclosingElement().equals(method)) throw error(site, "Unresolved varargs element type");
                    join.add(arrayLiteral(site, packed, values.subList(fixed, values.size())));
                }
            }
            return join;
        }

        private String enumProperty(MethodInvocationTree call, String property) {
            var target = call.getMethodSelect() instanceof MemberSelectTree select ? select.getExpression() : null;
            TypeMirror receiverType = target == null ? owner.asType() : type(target);
            return enumProperty(call, property, receiverType, target == null ? "this" : expr(target));
        }

        private String enumProperty(Tree call, String property, TypeMirror receiverType, String value) {
            if (!(receiverType instanceof DeclaredType t) || t.asElement().getKind() != ElementKind.ENUM || !sourceType(t.asElement()))
                throw error(call, "Unmapped enum receiver");
            var cls = (TypeElement) t.asElement();
            if (!plainEnum(cls)) return value + "." + property + "()";
            var arms = new StringJoiner("\n", "match (" + value + ") {\n", "\n" + "    ".repeat(depth) + "}");
            int index = 0;
            for (var member : cls.getEnclosedElements()) {
                if (member.getKind() != ElementKind.ENUM_CONSTANT) continue;
                String result = property.equals("name") ? quoted(call, member.getSimpleName().toString()) : Integer.toString(index++);
                arms.add("    ".repeat(depth + 1) + className(call, cls) + "." + name(call, member.getSimpleName()) + " -> " + result);
            }
            return arms.toString();
        }

        // The selected method type includes javac's substitutions, including
        // those inferred from the result context and not from any argument.
        private void inferArgument(TypeMirror formal, TypeMirror actual, Map<Element, TypeMirror> inferred) {
            if (formal instanceof ArrayType array && actual instanceof ArrayType supplied) {
                inferArgument(array.getComponentType(), supplied.getComponentType(), inferred);
            } else if (formal instanceof TypeVariable variable) {
                inferred.put(variable.asElement(), actual);
            } else if (formal instanceof WildcardType wildcard) {
                boolean upper = wildcard.getExtendsBound() != null;
                TypeMirror bound = upper ? wildcard.getExtendsBound() : wildcard.getSuperBound();
                if (actual instanceof WildcardType resolved)
                    actual = upper ? resolved.getExtendsBound() : resolved.getSuperBound();
                if (bound != null && actual != null) inferArgument(bound, actual, inferred);
            } else if (formal instanceof DeclaredType a && actual instanceof DeclaredType b && a.asElement().equals(b.asElement())) {
                if (a.getTypeArguments().size() != b.getTypeArguments().size()) return;
                for (int i = 0; i < a.getTypeArguments().size(); i++)
                    inferArgument(a.getTypeArguments().get(i), b.getTypeArguments().get(i), inferred);
            }
        }

        private boolean needsInference(TypeMirror type) {
            return switch (type) {
                case WildcardType _, javax.lang.model.type.IntersectionType _ -> true;
                case TypeVariable variable -> !(variable.asElement() instanceof TypeParameterElement p)
                    || !(p.getGenericElement() instanceof Parameterizable owner) || !owner.getTypeParameters().contains(p);
                case DeclaredType declared -> declared.getTypeArguments().stream().anyMatch(this::needsInference);
                case ArrayType array -> needsInference(array.getComponentType());
                default -> false;
            };
        }

        // Preserve a concrete specialization when it is visible through a
        // wildcard declaration, including through an inherited generic base.
        private TypeMirror specialization(TypeMirror declared, ExpressionTree value) {
            if (value == null || !(declared instanceof DeclaredType target) || !needsInference(target)) return declared;
            var pending = new ArrayDeque<TypeMirror>();
            pending.add(type(value));
            var seen = new HashSet<Element>();
            while (!pending.isEmpty()) {
                if (!(pending.removeFirst() instanceof DeclaredType candidate) || !seen.add(candidate.asElement())) continue;
                if (target.asElement().equals(candidate.asElement())) {
                    if (!needsInference(candidate) && mirrors.isAssignable(candidate, target)) return candidate;
                    return declared;
                }
                pending.addAll(mirrors.directSupertypes(candidate));
            }
            return declared;
        }

        private String methodArguments(MethodInvocationTree call, ExecutableElement method) {
            if (method.getTypeParameters().isEmpty()) return "";
            if (!call.getTypeArguments().isEmpty())
                return typeArguments(call, call.getTypeArguments().stream().map(this::type).toList());
            var selected = (ExecutableType) type(call.getMethodSelect());
            var inferred = new HashMap<Element, TypeMirror>();
            inferArgument(method.getReturnType(), selected.getReturnType(), inferred);
            for (int i = 0; i < method.getParameters().size(); i++)
                inferArgument(method.getParameters().get(i).asType(), selected.getParameterTypes().get(i), inferred);
            var arguments = new ArrayList<TypeMirror>();
            for (var parameter : method.getTypeParameters()) {
                var argument = inferred.get(parameter);
                // A captured existential has no source spelling. Leave deduction to
                // Jvav when an argument can supply the method's template parameter.
                if (argument != null && !call.getArguments().isEmpty() && needsInference(argument)) return "";
                if (argument == null) throw error(call, "Cannot recover inferred method argument " + parameter);
                arguments.add(argument);
            }
            return typeArguments(call, arguments);
        }

        private ExecutableElement sam(Tree site, TypeElement cls) {
            if (!elements.isFunctionalInterface(cls)) throw error(site, "Not a functional interface");
            for (var member : elements.getAllMembers(cls)) {
                if (!(member instanceof ExecutableElement method) || !method.getModifiers().contains(ABSTRACT)) continue;
                // Comparator explicitly redeclares Object.equals(Object).
                if (method.getSimpleName().contentEquals("equals") && method.getParameters().size() == 1
                    && method.getParameters().getFirst().asType().toString().equals("java.lang.Object")) continue;
                if (method.getParameters().isEmpty() && Set.of("hashCode", "toString").contains(method.getSimpleName().toString())) continue;
                if (!method.getTypeParameters().isEmpty()) throw error(site, "Generic functional method");
                return method;
            }
            throw error(site, "No functional method");
        }

        private ExecutableType descriptor(Tree site, DeclaredType target) {
            var cls = (TypeElement) target.asElement();
            if (!externalDfu && cls.getQualifiedName().contentEquals(REFERENCE)) {
                needsDfu = true;
                return (ExecutableType) mirrors.asMemberOf(target, sam(site, cls));
            }
            if (!callback(cls) && (!available(site, cls, null) || !cls.getInterfaces().isEmpty()))
                throw error(site, "Unmapped functional interface " + cls);
            if (target.getTypeArguments().size() != cls.getTypeParameters().size()) throw error(site, "Raw generic type " + target);
            var method = sam(site, cls);
            if (!callback(cls) && externalType(cls)) requireBinding(site, cls, method);
            return (ExecutableType) mirrors.asMemberOf(target, method);
        }

        private String functionSlot(Tree site, TypeMirror type, Captures captures, boolean input) {
            if (type instanceof WildcardType wildcard) {
                // A consumer accepts the lower bound. A producer promises the upper bound.
                var bound = input ? wildcard.getSuperBound() : wildcard.getExtendsBound();
                if (bound != null) return typeName(site, bound, captures);
                if (!input) return "object";
            }
            return typeName(site, type, captures);
        }

        private String functionType(Tree site, ExecutableType signature, Captures captures) {
            var params = new StringJoiner(", ", "(", ") -> ");
            for (var parameter : signature.getParameterTypes()) params.add(functionSlot(site, parameter, captures, true));
            return params + functionSlot(site, signature.getReturnType(), captures, false);
        }

        private String adapterName(Tree site, TypeElement cls) {
            return qualified(site, cls, "j_callback_" + localClassName(site, cls));
        }

        private String closure(Tree site, DeclaredType target, String params, String code) {
            String literal = "{ " + (params.isEmpty() ? "" : params + " ") + "-> " + code + " }";
            var cls = (TypeElement) target.asElement();
            if (!externalDfu && cls.getQualifiedName().contentEquals(REFERENCE)) return "j_dfu.named_type(" + literal + ")";
            if (callback(cls)) return literal;
            return adapterName(site, cls) + typeArguments(site, target.getTypeArguments()) + "(" + literal + ")";
        }

        private DeclaredType functionalTarget(ExpressionTree tree) {
            if (type(tree) instanceof DeclaredType target) return target;
            throw error(tree, "Unsupported functional target");
        }

        private String lambda(LambdaExpressionTree lambda) {
            var target = functionalTarget(lambda);
            var signature = descriptor(lambda, target);
            var params = new StringJoiner(", ");
            for (var p : lambda.getParameters()) {
                if (!p.getModifiers().getAnnotations().isEmpty()) throw error(p, "Annotated lambda parameter");
                params.add(binding(p));
            }
            var copies = new StringBuilder();
            for (var p : lambda.getParameters()) if (reassigned.contains(symbol(p))) copies.append(copyParameter(p)).append("; ");
            String code;
            if (lambda.getBody() instanceof ExpressionTree expression) {
                code = signature.getReturnType().getKind() == TypeKind.VOID ? action(expression) : expr(expression);
            } else {
                int start = body.length();
                int saved = depth;
                try {
                    depth++;
                    for (var statement : ((BlockTree) lambda.getBody()).getStatements()) statement(statement);
                    code = "\n" + body.substring(start) + "    ".repeat(saved);
                } finally {
                    body.setLength(start);
                    depth = saved;
                }
            }
            return closure(lambda, target, params.toString(), copies + code);
        }

        private String lambdaParameters(Tree site, ExecutableType signature, List<String> values) {
            var params = new StringJoiner(", ");
            for (var type : signature.getParameterTypes()) {
                String id = "j_arg_" + values.size();
                params.add(id + ": " + typeName(site, type));
                values.add(id);
            }
            return params.toString();
        }

        private String methodReference(MemberReferenceTree ref) {
            var target = functionalTarget(ref);
            var signature = descriptor(ref, target);
            var qualifier = ref.getQualifierExpression();
            if (!(symbol(ref) instanceof ExecutableElement method) || method.isVarArgs() || type(qualifier).getKind() == TypeKind.ARRAY)
                throw error(ref, "Unsupported method reference");
            var cls = (TypeElement) method.getEnclosingElement();
            var values = new ArrayList<String>();
            String params = lambdaParameters(ref, signature, values);
            boolean constructor = ref.getMode() == MemberReferenceTree.ReferenceMode.NEW;
            boolean isStatic = method.getModifiers().contains(STATIC);
            boolean unbound = !constructor && !isStatic && symbol(qualifier) instanceof TypeElement;
            boolean ignored = signature.getReturnType().getKind() == TypeKind.VOID;
            String receiver = unbound ? values.removeFirst() : null;
            if (values.size() != method.getParameters().size()) throw error(ref, "Unsupported method reference arity");
            String args = "(" + String.join(", ", values) + ")";
            String id = method.getSimpleName().toString();
            String capture = null;
            String code;
            if (constructor) {
                TypeMirror result = type(qualifier);
                if (result instanceof DeclaredType raw && raw.getTypeArguments().isEmpty() && !cls.getTypeParameters().isEmpty()
                    && signature.getReturnType() instanceof DeclaredType inferred
                    && (inferred.asElement().equals(cls) || (!collection(raw).isEmpty() && collection(raw).equals(collection(inferred)))))
                    result = inferred;
                if (platform(cls.getQualifiedName().toString())) code = platformCall(ref, method, null, values, result);
                else if (!collection(result).isEmpty()) code = constructCollection(ref, result, method, values);
                else if (pair(cls.getQualifiedName().toString()) && values.size() == 2) code = typeName(ref, result) + args;
                else if (available(ref, cls, method) && !inner(cls) && method.getTypeParameters().isEmpty()) code = typeName(ref, result) + args;
                else throw error(ref, "Unsupported constructor reference");
            } else if (generatedEnumMethod(method) && sourceType(cls)) {
                code = enumHelper(ref, cls) + "." + id + args;
            } else if (isStatic && pair(cls.getQualifiedName().toString()) && id.equals("of") && values.size() == 2) {
                imports.add("std.utility");
                code = "std.utility.make_pair" + args;
            } else if (isStatic && id.equals("sum") && Set.of("java.lang.Integer", "java.lang.Long", "java.lang.Double").contains(cls.getQualifiedName().toString())) {
                code = "(" + values.getFirst() + " + " + values.getLast() + ")";
            } else if (isStatic && id.equals("stream") && cls.getQualifiedName().contentEquals("java.util.Arrays") && values.size() == 1) {
                imports.add("std.collections.sequence");
                code = values.getFirst() + ".as_sequence()";
            } else if (isStatic && stream(cls.asType()) && id.equals("empty")) {
                ranges();
                code = "vector<" + streamElement(ref, signature.getReturnType()) + ">().as_sequence()";
            } else if (isStatic && collectionFactory(cls, id)) {
                code = factory(ref, signature.getReturnType(), values);
            } else if (isStatic && cls.getQualifiedName().contentEquals("java.lang.Math") && MATH.contains(id)) {
                code = mathCall(ref, method, values);
            } else if (cls.getQualifiedName().contentEquals("java.io.PrintStream") && (id.equals("println") || id.equals("print"))
                && symbol(qualifier) instanceof VariableElement out && out.getSimpleName().contentEquals("out")
                && out.getEnclosingElement().toString().equals("java.lang.System")) {
                for (var parameter : signature.getParameterTypes()) checkPrintable(ref, parameter);
                imports.add("std.io");
                code = id + args;
            } else {
                if (isStatic) receiver = staticOwner(ref, cls);
                else if (!unbound) {
                    if (qualifier instanceof IdentifierTree q && (q.getName().contentEquals("this") || q.getName().contentEquals("super")))
                        receiver = expr(qualifier);
                    else {
                        capture = expr(qualifier);
                        receiver = "j_receiver";
                    }
                }
                if (cls.getQualifiedName().contentEquals("java.lang.Class") && !isStatic)
                    code = tokenCall(ref, receiver, id, values, signature.getReturnType());
                else if (platform(cls.getQualifiedName().toString())) {
                    code = platformCall(ref, method, receiver, values, signature.getReturnType());
                    if (nullablePlatform(method) && !ignored) code = "(" + code + ")!!";
                } else if (cls.getQualifiedName().contentEquals("java.lang.Enum") && (id.equals("name") || id.equals("ordinal"))) {
                    TypeMirror input = unbound ? signature.getParameterTypes().getFirst() : type(qualifier);
                    code = enumProperty(ref, id, input, receiver);
                } else if (cls.getQualifiedName().contentEquals(BYTE_BUF) || cls.getQualifiedName().contentEquals(UNPOOLED))
                    code = bufferCall(ref, method, receiver, values);
                else code = isStatic ? null : libraryCall(ref, method, type(qualifier), receiver, values, ignored);
                if (code == null) {
                    if (!isStatic && !unbound) checkViewMember(qualifier, method);
                    checkSourceCall(ref, method, cls, id);
                    var explicit = ref.getTypeArguments();
                    String template = explicit == null ? "" : typeArguments(ref, explicit.stream().map(this::type).toList());
                    code = receiver + "." + name(ref, method.getSimpleName()) + template + args;
                }
            }
            if (ignored && (constructor || method.getReturnType().getKind() != TypeKind.VOID)) code = "discard " + code;
            String result = closure(ref, target, params, code);
            // A bound reference evaluates its receiver once, even if never invoked.
            if (capture == null) return result;
            return "do { val j_receiver = " + capture + "; val j_result: " + typeName(ref, target) + " = " + result + "; j_result }";
        }

        private String arrayLiteral(Tree site, TypeMirror array, List<? extends ExpressionTree> values) {
            String init = typeName(site, array) + "()";
            if (values.isEmpty()) return init;
            var component = ((ArrayType) array).getComponentType();
            var result = new StringBuilder("do { val j_array = ").append(init).append("; j_array.reserve(").append(values.size()).append("); ");
            for (var item : values) {
                String value = expr(item);
                if (component.getKind().isPrimitive() && component.getKind() != type(item).getKind())
                    value = "(" + value + ") as " + typeName(item, component);
                result.append("j_array.push_back(").append(value).append("); ");
            }
            return result.append("j_array }").toString();
        }

        private String newArray(NewArrayTree array) {
            if (array.getInitializers() != null) return arrayLiteral(array, type(array), array.getInitializers());
            var component = ((ArrayType) type(array)).getComponentType();
            if (array.getDimensions().size() != 1 || !component.getKind().isPrimitive())
                throw error(array, "Unsupported array dimensions or default null elements");
            String zero = switch (component.getKind()) {
                case BOOLEAN -> "false";
                case FLOAT -> "0.0f";
                case DOUBLE -> "0.0";
                default -> "(0 as " + typeName(array, component) + ")";
            };
            needsArrayError = true;
            return "do { val j_length = (" + expr(array.getDimensions().getFirst()) + ") as int; "
                + "if (j_length < 0) throw j_array_error.negative_length; val j_array = " + typeName(array, type(array))
                + "(); j_array.reserve(j_length as usize); while (j_array.size() < (j_length as usize)) { j_array.push_back(" + zero + ") }; j_array }";
        }

        private String constructCollection(Tree site, TypeMirror target, ExecutableElement ctor, List<String> values) {
            String init = typeName(site, target) + "()";
            if (values.isEmpty()) return init;
            if (values.size() == 1 && ctor.getParameters().getFirst().asType().getKind() == TypeKind.INT)
                return "do { val j_items = " + init + "; j_items.reserve((" + values.getFirst() + ") as usize); j_items }";
            if (values.size() == 1) {
                var input = ctor.getParameters().getFirst().asType();
                if (javaType(target, "java.util.EnumMap") && javaType(input, "java.lang.Class"))
                    return "do { discard " + values.getFirst() + "; " + init + " }";
                if (range(input) || !collection(input).isEmpty()) return copyCollection(site, target, values.getFirst());
            }
            throw error(site, "Unsupported collection constructor");
        }

        private String factory(Tree site, TypeMirror target, List<String> values) {
            String kind = collection(target);
            String init = typeName(site, target) + "()";
            if (values.isEmpty()) return init;
            var result = new StringBuilder("do { val j_items = ").append(init).append("; ");
            for (int i = 0; i < values.size(); i++) {
                String value = values.get(i);
                switch (kind) {
                    case "vector" -> result.append("j_items.push_back(").append(value).append("); ");
                    case "hash_set" -> result.append("discard j_items.insert(").append(value).append("); ");
                    case "hash_map" -> result.append("discard j_items.put(").append(value).append(", ").append(values.get(++i)).append("); ");
                    default -> throw error(site, "Unsupported collection factory");
                }
            }
            return result.append("j_items }").toString();
        }

        private void ranges() {
            adapters.add("j_ranges.jvav");
            imports.addAll(List.of("std.collections", "std.collections.sequence", "std.utility"));
        }

        private final Set<Element> slices = new HashSet<>();

        private boolean slice(ExpressionTree expression) {
            var tree = ungroup(expression);
            if (tree instanceof MethodInvocationTree call && call.getMethodSelect() instanceof MemberSelectTree access)
                return access.getIdentifier().contentEquals("subList") && collection(type(access.getExpression())).equals("vector");
            return tree instanceof IdentifierTree id && slices.contains(symbol(id));
        }

        private String mapView(Tree site, TypeMirror source, String target, String id) {
            ranges();
            if (!(source instanceof DeclaredType map) || map.getTypeArguments().size() != 2) throw error(site, "Raw map view");
            String key = typeName(site, map.getTypeArguments().getFirst());
            String value = typeName(site, map.getTypeArguments().getLast());
            String pair = "pair<" + key + ", " + value + ">";
            String item = id.equals("values") ? value : id.equals("keySet") ? key : pair;
            String member = id.equals("values") ? ".second" : id.equals("keySet") ? ".first" : "";
            return "do { val j_source = " + target + "; val j_select: (" + pair + ") -> " + item + " = { j_entry -> j_entry" + member
                + " }; j_ranges.map_view<" + item + ", typeof(j_source), typeof(j_select)>(j_source, j_select) }";
        }

        private String collectionCall(Tree site, String kind, String target, ExecutableElement method, List<String> values, boolean ignored) {
            String id = method.getSimpleName().toString();
            int n = values.size();
            String first = n > 0 ? values.getFirst() : "";
            String index = "(" + first + ") as usize";
            String tail = n > 1 ? values.get(1) : "";
            boolean map = kind.equals("map") || kind.equals("hash_map");
            boolean set = kind.equals("set") || kind.equals("hash_set");
            if (id.equals("addAll") && n == 1 && !map) {
                ranges();
                return "j_ranges.add_all(" + target + ", " + first + ")";
            }
            if (id.equals("size")) return "(" + target + ".size() as int)";
            if (id.equals("isEmpty")) return target + ".empty()";
            if (id.equals("clear")) return target + ".clear()";
            if (id.equals("contains") || id.equals("containsKey")) return target + ".contains(" + first + ")";
            if (id.equals("forEach") && !map) return target + ".for_each(" + first + ")";
            if (map) {
                if (id.equals("computeIfAbsent") && site instanceof MethodInvocationTree call) {
                    var fn = call.getArguments().getLast();
                    return "do { val j_map = " + target + "; val j_key = " + first + "; val j_factory: " + typedCallback(fn) + " = " + tail
                        + "; val j_old = j_map.get(j_key); j_old.has_value ? j_old!! : do { val j_new = j_factory(j_key); discard j_map.put(j_key, j_new); j_new } }";
                }
                if (!ignored && site instanceof MethodInvocationTree && (id.equals("put") || id.equals("putIfAbsent") || id.equals("remove") && n == 1)) {
                    String input = n == 2 ? "val j_value = " + tail + "; " : "";
                    String write = n == 1 ? "discard j_map.remove(j_key)" : "discard j_map.put(j_key, j_value)";
                    if (id.equals("putIfAbsent")) write = "if (!j_old.has_value) { " + write + " }";
                    return "do { val j_map = " + target + "; val j_key = " + first + "; " + input + "val j_old = j_map.get(j_key); " + write + "; j_old }";
                }
                if (ignored && id.equals("putIfAbsent")) return "do { val j_map = " + target + "; val j_key = " + first + "; val j_value = " + tail
                    + "; !j_map.contains(j_key) && j_map.put(j_key, j_value) }";
                if (id.equals("forEach") && n == 1) {
                    String callback = site instanceof MethodInvocationTree call ? typedCallback(call.getArguments().getFirst()) : "";
                    if (!callback.isEmpty()) return "do { val j_source = " + target + "; val j_visit: " + callback + " = " + first
                        + "; for (j_entry in j_source) { j_visit(j_entry.first, j_entry.second) } }";
                }
                if (id.equals("putAll")) return "do { val j_map = " + target + "; for (j_entry in " + first + ") { discard j_map.put(j_entry.first, j_entry.second) } }";
                if (id.equals("containsValue")) return "do { val j_map = " + target + "; val j_item = " + first + "; j_map.any { entry -> entry.second == j_item } }";
                if (id.equals("get") && site instanceof MethodInvocationTree) return target + ".get(" + first + ")";
                if (ignored && (id.equals("put") || id.equals("get") || (id.equals("remove") && n == 1)))
                    return target + "." + id + "(" + String.join(", ", values) + ")";
                // Java evaluates the fallback even when the key exists.
                if (id.equals("getOrDefault")) return "do { val j_map = " + target + "; val j_key = " + first
                    + "; val j_default = " + tail + "; j_map.get(j_key) ?: j_default }";
            } else if (set) {
                if (id.equals("add")) return target + ".insert(" + first + ")";
                if (id.equals("remove")) return target + ".remove(" + first + ")";
            } else if (id.equals("add") && n == 2) {
                return target + ".insert(" + index + ", " + tail + ")";
            } else if (id.equals("add") || id.equals("offer") || id.equals("offerFirst") || id.equals("offerLast")) {
                String push = id.equals("offerFirst") ? "push_front" : "push_back";
                return "do { " + target + "." + push + "(" + first + "); true }";
            } else if (kind.equals("vector")) {
                boolean part = site instanceof MethodInvocationTree call && call.getMethodSelect() instanceof MemberSelectTree access && slice(access.getExpression());
                if (id.equals("sort") && !part) {
                    ranges();
                    return "j_ranges.sort_list(" + target + ", " + first + ")";
                }
                if (id.equals("subList") && !part) {
                    ranges();
                    return "j_ranges.sublist(" + target + ", " + first + ", " + tail + ")";
                }
                if (id.equals("indexOf") || (id.equals("remove") && method.getParameters().getFirst().asType().getKind() != TypeKind.INT)) {
                    ranges();
                    return "j_ranges." + (id.equals("indexOf") ? "index_of" : "remove_item") + "(" + target + ", " + first + ")";
                }
                if (id.equals("get")) return part ? target + ".read(" + index + ")" : target + "[" + index + "]";
                if (part && id.equals("set")) return target + ".replace(" + index + ", " + tail + ")";
                if (id.equals("getFirst")) return target + ".first()!!";
                if (id.equals("getLast")) return target + ".last()!!";
                if (id.equals("set")) return "do { val j_list = " + target + "; val j_index = " + index
                    + "; val j_value = " + tail + "; val j_old = j_list[j_index]; j_list[j_index] = j_value; j_old }";
                if (id.equals("remove") && method.getParameters().getFirst().asType().getKind() == TypeKind.INT)
                    return target + ".remove_at(" + index + ")";
            } else if (kind.equals("deque")) {
                switch (id) {
                    case "addFirst", "push" -> { return target + ".push_front(" + first + ")"; }
                    case "addLast" -> { return target + ".push_back(" + first + ")"; }
                    case "element", "getFirst" -> { return target + ".front()"; }
                    case "getLast" -> { return target + ".back()"; }
                    case "pop", "removeFirst", "remove" -> { if (n == 0) return target + ".pop_front()"; }
                    case "removeLast" -> { return target + ".pop_back()"; }
                }
            }
            throw error(site, "Unmapped call " + method.getEnclosingElement() + "." + id);
        }

        private String libraryCall(Tree site, ExecutableElement method, TypeMirror receiverType, String target, List<String> values, boolean ignored) {
            var cls = (TypeElement) method.getEnclosingElement();
            String id = method.getSimpleName().toString();
            if (id.equals("stream") && values.isEmpty()) {
                if (cls.getQualifiedName().contentEquals("java.util.Optional"))
                    return optionalSequence(target, typeOfOptional(site, receiverType));
                if (range(receiverType) || !collection(receiverType).isEmpty()) {
                    imports.add("std.collections.sequence");
                    return target + ".as_sequence()";
                }
            }
            if ((pair(cls.getQualifiedName().toString()) || cls.getQualifiedName().contentEquals("java.util.Map.Entry")) && values.isEmpty()) {
                return switch (id) {
                    case "getFirst", "getLeft", "getKey" -> target + ".first";
                    case "getSecond", "getRight", "getValue" -> target + ".second";
                    default -> throw error(site, "Unmapped call " + cls + "." + id);
                };
            }
            if (callback(cls) && method.equals(sam(site, cls)))
                return target + "(" + String.join(", ", values) + ")";
            if (range(receiverType) && Set.of("forEach", "contains", "size", "isEmpty", "clear").contains(id))
                return collectionCall(site, "range", target, method, values, ignored);
            String kind = collection(receiverType);
            if ((kind.equals("hash_map") || kind.equals("map")) && Set.of("keySet", "values", "entrySet").contains(id))
                return mapView(site, receiverType, target, id);
            if (!kind.isEmpty()) return collectionCall(site, kind, target, method, values, ignored);
            if (cls.getQualifiedName().contentEquals("java.lang.String") && values.isEmpty()) {
                if (id.equals("isEmpty")) return "(" + target + ".size() == 0)";
                if (id.equals("length")) {
                    imports.add("std.text.encoding");
                    return "((encode_utf16(" + target + ").length / 2) as int)";
                }
            }
            return null;
        }

        private static boolean collectionFactory(TypeElement cls, String id) {
            String host = cls.getQualifiedName().toString();
            return (id.equals("of") && Set.of("java.util.List", "java.util.Map", "java.util.Set", "com.google.common.collect.ImmutableList",
                "com.google.common.collect.ImmutableSet", "com.google.common.collect.ImmutableMap").contains(host))
                || (host.equals("java.util.Collections") && Set.of("emptyList", "emptyMap", "emptySet", "singleton", "singletonList", "singletonMap").contains(id));
        }

        private String mathCall(Tree site, ExecutableElement method, List<String> arguments) {
            String id = method.getSimpleName().toString();
            var result = method.getReturnType();
            if (id.equals("fma") && result.getKind() != TypeKind.DOUBLE) throw error(site, "Only double fma is supported");
            imports.add("std.math");
            String call = "std.math." + id + "(" + String.join(", ", arguments) + ")";
            if (id.equals("abs") && (result.getKind() == TypeKind.INT || result.getKind() == TypeKind.LONG))
                return "(" + call + " as " + typeName(site, result) + ")";
            if (!(id.equals("min") || id.equals("max")) || !(result.getKind() == TypeKind.FLOAT || result.getKind() == TypeKind.DOUBLE)) return call;
            // Java propagates either NaN and orders negative zero before positive zero.
            imports.add("std.memory");
            String bits = result.getKind() == TypeKind.FLOAT ? "int" : "int64";
            String pick = id.equals("min") ? "j_left" : "j_right";
            String other = id.equals("min") ? "j_right" : "j_left";
            return "do { val j_left = " + arguments.getFirst() + "; val j_right = " + arguments.getLast()
                + "; j_left != j_left ? j_left : j_right != j_right ? j_right : j_left == 0 && j_right == 0 ? "
                + "(bit_cast<" + bits + ">(j_left) < 0 ? " + pick + " : " + other + ") : std.math." + id + "(j_left, j_right) }";
        }

        private String printValue(ExpressionTree input) {
            var value = type(input);
            if (javaType(value, UUID)) return expr(input) + ".toString()";
            if (javaType(value, PATH)) return expr(input) + ".text";
            checkPrintable(input, value);
            return expr(input);
        }

        private void checkPrintable(Tree site, TypeMirror type) {
            switch (type.getKind()) {
                case BOOLEAN, BYTE, SHORT, INT, LONG -> {}
                default -> {
                    if (!type.toString().equals("java.lang.String"))
                        throw error(site, "No direct std.io mapping for printing " + type);
                }
            }
        }

        private void checkSourceCall(Tree site, ExecutableElement method, TypeElement cls, String id) {
            if (generatedEnumMethod(method) && !externalType(cls)) throw error(site, "Unmapped enum method " + cls + "." + id);
            if (cls.getKind() == ElementKind.RECORD && trees.getTree(method) == null && elements.recordComponentFor(method) == null)
                throw error(site, "Unsupported generated record method " + id);
            if (closeable(cls) && id.equals("close") && method.getParameters().isEmpty()) return;
            if (!available(site, cls, method) || method.getKind() == ElementKind.CONSTRUCTOR) throw error(site, "Unmapped call " + cls + "." + id);
        }

        private static boolean stream(TypeMirror type) {
            if (!(type instanceof DeclaredType t)) return false;
            return switch (((TypeElement) t.asElement()).getQualifiedName().toString()) {
                case "java.util.stream.Stream", "java.util.stream.IntStream", "java.util.stream.LongStream", "java.util.stream.DoubleStream" -> true;
                default -> false;
            };
        }

        private String streamElement(Tree site, TypeMirror type) {
            var declared = (DeclaredType) type;
            return switch (declared.asElement().getSimpleName().toString()) {
                case "IntStream" -> "int";
                case "LongStream" -> "int64";
                case "DoubleStream" -> "double";
                default -> {
                    if (declared.getTypeArguments().isEmpty()) throw error(site, "Raw generic type " + type);
                    yield typeName(site, declared.getTypeArguments().getFirst());
                }
            };
        }

        private String collector(MethodInvocationTree call, String source, MethodInvocationTree collector, ExecutableElement factory) {
            String name = factory.getSimpleName().toString();
            var args = collector.getArguments();
            int n = args.size();
            String host = factory.getEnclosingElement().toString();
            if (host.equals("com.google.common.collect.ImmutableList") && name.equals("toImmutableList") && n == 0) return source + ".to_vector()";
            if (host.equals("com.google.common.collect.ImmutableSet") && name.equals("toImmutableSet") && n == 0) return source + ".to<hash_set>()";
            if (host.equals("com.google.common.collect.ImmutableMap") && name.equals("toImmutableMap")) name = "toMap";
            else if (!host.equals("java.util.stream.Collectors")) throw error(collector, "Unsupported stream collector " + host + "." + name);
            if (n == 0) {
                return switch (name) {
                    case "toList", "toUnmodifiableList" -> source + ".to_vector()";
                    case "toSet", "toUnmodifiableSet" -> source + ".to<hash_set>()";
                    case "counting" -> "(" + source + ".count({ j_item -> true }) as int64)";
                    case "joining" -> source + ".join_to_string(\"\")";
                    default -> throw error(collector, "Unsupported stream collector " + name);
                };
            }
            ranges();
            if (name.equals("joining") && n == 3) return "j_ranges.joining(" + source + ", " + args.stream().map(this::expr).collect(Collectors.joining(", ")) + ")";
            if (name.equals("toCollection") && args.getFirst() instanceof MemberReferenceTree ref && ref.getMode() == MemberReferenceTree.ReferenceMode.NEW
                && !collection(type(call)).isEmpty()) return copyCollection(call, type(call), source);
            if ((name.equals("toMap") || name.equals("toUnmodifiableMap")) && (n == 2 || n == 3)) {
                String merge = n == 3 ? expr(args.getLast()) : "{ j_a, j_b -> throw j_ranges.range_error.duplicate_key }";
                return "j_ranges.collect_map(" + source + ", " + expr(args.getFirst()) + ", " + expr(args.get(1)) + ", " + merge + ")";
            }
            if (n == 1) {
                String arg = expr(args.getFirst());
                return switch (name) {
                    case "joining" -> source + ".join_to_string(" + arg + ")";
                    case "groupingBy" -> source + ".group_by(" + arg + ")";
                    case "summingInt", "summingDouble", "summingLong" -> source + ".map(" + arg + ").sum()";
                    case "averagingInt", "averagingDouble", "averagingLong" -> "(" + source + ".map(" + arg + ").average() ?: 0.0)";
                    case "minBy", "maxBy" -> "j_ranges.extremum(" + source + ", " + arg + ", " + name.equals("maxBy") + ")";
                    case "reducing" -> source + ".reduce(" + arg + ")";
                    default -> throw error(collector, "Unsupported stream collector " + name);
                };
            }
            throw error(collector, "Unsupported stream collector " + name);
        }

        private String streamCall(MethodInvocationTree call, ExecutableElement method, String id) {
            imports.add("std.collections");
            imports.add("std.collections.sequence");
            var values = call.getArguments();
            int n = values.size();
            if (method.getModifiers().contains(STATIC)) {
                if (call.getMethodSelect() instanceof MemberSelectTree select && !(symbol(select.getExpression()) instanceof TypeElement))
                    throw error(call, "Static call through an instance");
                if (id.equals("range") || id.equals("rangeClosed")) {
                    ranges();
                    return "j_ranges.interval<" + streamElement(call, type(call)) + ">(" + String.join(", ", argumentValues(call, method, values)) + ", " + id.equals("rangeClosed") + ")";
                }
                if (id.equals("ofNullable")) {
                    String item = streamElement(call, type(call));
                    return "do { val j_input: " + optionalType(item) + " = " + optionalValue(values.getFirst()) + "; "
                        + optionalSequence("j_input", item) + " }";
                }
                if (id.equals("iterate") || id.equals("generate")) {
                    ranges();
                    String item = streamElement(call, type(call));
                    if (id.equals("generate")) return "j_ranges.generate<" + item + ">(" + expr(values.getFirst()) + ")";
                    String accept = n == 3 ? expr(values.get(1)) : "{ j_item -> true }";
                    return "j_ranges.iterate<" + item + ">(" + expr(values.getFirst()) + ", " + accept + ", " + expr(values.getLast()) + ")";
                }
                if (id.equals("stream") && n == 3 && type(values.getFirst()).getKind() == TypeKind.ARRAY) {
                    ranges();
                    return "j_ranges.sublist(" + values.stream().map(this::expr).collect(Collectors.joining(", ")) + ").as_sequence()";
                }
                if (id.equals("concat")) return expr(values.getFirst()) + ".concat(" + expr(values.getLast()) + ")";
                if (id.equals("stream") && n == 1 && type(values.getFirst()).getKind() == TypeKind.ARRAY)
                    return expr(values.getFirst()) + ".as_sequence()";
                if (id.equals("of") || id.equals("empty")) {
                    if (method.isVarArgs() && n == 1 && type(values.getFirst()).getKind() == TypeKind.ARRAY
                        && mirrors.isAssignable(type(values.getFirst()), ((ExecutableType) type(call.getMethodSelect())).getParameterTypes().getFirst()))
                        return expr(values.getFirst()) + ".as_sequence()";
                    String element = streamElement(call, type(call));
                    var result = new StringBuilder("do { val j_items = vector<").append(element).append(">(); ");
                    for (var value : values) result.append("j_items.push_back(").append(expr(value)).append("); ");
                    return result.append("j_items.as_sequence() }").toString();
                }
                throw error(call, "Unsupported stream factory " + id);
            }
            if (!(call.getMethodSelect() instanceof MemberSelectTree select)) throw error(call, "Unsupported stream receiver");
            var receiver = select.getExpression();
            String source = expr(receiver);
            if (id.equals("stream") && n == 0) return source + ".as_sequence()";
            if (n == 0) {
                return switch (id) {
                    case "toList" -> source + ".to_vector()";
                    case "findFirst", "findAny" -> source + ".element_at(0)";
                    case "count" -> "(" + source + ".count({ j_item -> true }) as int64)";
                    case "distinct", "sorted" -> source + "." + id + "()";
                    case "boxed", "sequential", "unordered" -> source;
                    case "isParallel" -> "do { discard " + source + "; false }";
                    case "toArray" -> source + ".to_vector()";
                    case "asLongStream", "asDoubleStream" -> source + ".map { j_item -> j_item as " + streamElement(call, type(call)) + " }";
                    case "average" -> source + ".average()";
                    case "min", "max" -> source + ".reduce { j_a, j_b -> j_a " + (id.equals("min") ? "<=" : ">=") + " j_b ? j_a : j_b }";
                    case "sum" -> source + ".fold((0 as " + streamElement(call, type(receiver)) + "), { j_a, j_b -> j_a + j_b })";
                    default -> throw error(call, "Unsupported stream operation " + id);
                };
            }
            if (id.equals("reduce") && n == 2) return source + ".fold(" + expr(values.getFirst()) + ", " + expr(values.getLast()) + ")";
            if (n != 1) throw error(call, "Unsupported stream overload " + id);
            var argument = values.getFirst();
            if (id.equals("collect") && argument instanceof MethodInvocationTree collector && symbol(collector) instanceof ExecutableElement factory)
                return collector(call, source, collector, factory);
            if (id.equals("toArray") && argument instanceof MemberReferenceTree ref && ref.getMode() == MemberReferenceTree.ReferenceMode.NEW
                && type(ref.getQualifierExpression()).getKind() == TypeKind.ARRAY) return source + ".to_vector()";
            if (Set.of("sorted", "min", "max", "peek").contains(id)) {
                ranges();
                String function = id.equals("sorted") ? "ordered" : id.equals("peek") ? "peek" : "extremum";
                String option = function.equals("extremum") ? ", " + id.equals("max") : "";
                return "j_ranges." + function + "(" + source + ", " + expr(argument) + option + ")";
            }
            if (id.equals("limit") || id.equals("skip")) {
                String count = expr(argument);
                if (!(argument instanceof LiteralTree literal && literal.getValue() instanceof Number number && number.longValue() >= 0)) {
                    needsStreamError = true;
                    count = "do { val j_count = " + count + "; if (j_count < 0) throw j_stream_error.negative_count; j_count }";
                }
                return source + (id.equals("limit") ? ".take(" : ".drop(") + "(" + count + ") as usize)";
            }
            String operation = switch (id) {
                case "filter", "reduce" -> id;
                case "map", "mapToInt", "mapToLong", "mapToDouble", "mapToObj" -> "map";
                case "flatMap", "flatMapToInt", "flatMapToLong", "flatMapToDouble" -> "flat_map";
                case "takeWhile" -> "take_while";
                case "dropWhile" -> "drop_while";
                case "anyMatch" -> "any";
                case "allMatch" -> "all";
                case "noneMatch" -> "none";
                case "forEach", "forEachOrdered" -> "for_each";
                default -> throw error(call, "Unsupported stream operation " + id);
            };
            return source + "." + operation + "(" + expr(argument) + ")";
        }

        private String typeOfOptional(Tree site, TypeMirror receiver) {
            if (site instanceof MemberReferenceTree ref && symbol(ref.getQualifierExpression()) instanceof TypeElement)
                receiver = descriptor(ref, functionalTarget(ref)).getParameterTypes().getFirst();
            if (receiver instanceof DeclaredType declared && declared.getTypeArguments().size() == 1)
                return typeName(site, declared.getTypeArguments().getFirst());
            throw error(site, "Unresolved optional stream element");
        }

        private String optionalSequence(String receiver, String element) {
            imports.add("std.collections");
            imports.add("std.collections.sequence");
            return "do { val j_opt = " + receiver + "; val j_items = vector<" + element
                + ">(); if (j_opt.has_value) j_items.push_back(j_opt!!); j_items.as_sequence() }";
        }

        private String optionalCall(MethodInvocationTree call, String id) {
            var arguments = call.getArguments();
            if (id.equals("ofNullable") || id.equals("of") || id.equals("empty")) {
                String value = switch (id) {
                    case "empty" -> "null";
                    case "of" -> expr(arguments.getFirst());
                    default -> optionalValue(arguments.getFirst());
                };
                return "do { val j_optional: " + typeName(call, type(call)) + " = " + value + "; j_optional }";
            }
            if (!(call.getMethodSelect() instanceof MemberSelectTree access)) throw error(call, "Unsupported optional receiver");
            String source = expr(access.getExpression());
            if (arguments.isEmpty()) {
                return switch (id) {
                    case "stream" -> optionalSequence(source, streamElement(call, type(call)));
                    case "get", "getAsInt", "getAsDouble", "getAsLong", "orElseThrow" -> "(" + source + ")!!";
                    case "isPresent" -> "(" + source + ").has_value";
                    case "isEmpty" -> "!(" + source + ").has_value";
                    default -> throw error(call, "Unmapped call java.util.Optional." + id);
                };
            }
            var argument = arguments.getFirst();
            if (id.equals("orElseThrow") && arguments.size() == 1) {
                String raise;
                if (argument instanceof LambdaExpressionTree lambda && lambda.getBody() instanceof NewClassTree creation)
                    raise = exceptionCode(creation);
                else if (argument instanceof MemberReferenceTree ref && ref.getMode() == MemberReferenceTree.ReferenceMode.NEW
                    && symbol(ref) instanceof ExecutableElement ctor && ctor.getParameters().isEmpty()
                    && ctor.getEnclosingElement() instanceof TypeElement cls && ExceptionCodes.supported(cls))
                    raise = "throw j_java_errors.code." + ExceptionCodes.code(cls);
                else throw error(call, "Unsupported exception supplier");
                return "do { val j_opt = " + source + "; if (!j_opt.has_value) { " + raise + " }; j_opt!! }";
            }
            if (nullFallback(call)) return source;
            if (id.equals("map") || id.equals("flatMap") || id.equals("filter")) {
                String result = typeName(call, type(call));
                String present = id.equals("filter") ? "(j_fn(j_value!!) ? j_value : null)" : "j_fn(j_value!!)";
                return "do { val j_value = " + source + "; val j_fn: " + typeName(argument, type(argument)) + " = " + expr(argument)
                    + "; val j_result: " + result + " = j_value.has_value ? " + present + " : null; j_result }";
            }
            if (id.equals("orElse"))
                return "do { val j_value = " + source + "; val j_fallback = " + expr(argument) + "; j_value ?: j_fallback }";
            if (id.equals("orElseGet") || id.equals("ifPresent")) {
                String start = "do { val j_value = " + source + "; val j_fn: " + typeName(argument, type(argument)) + " = " + expr(argument) + "; ";
                return start + (id.equals("orElseGet") ? "j_value ?: j_fn() }" : "if (j_value.has_value) j_fn(j_value!!) }");
            }
            throw error(call, "Unmapped call java.util.Optional." + id);
        }

        private static boolean pair(String host) {
            return host.equals("com.mojang.datafixers.util.Pair") || host.equals("org.apache.commons.lang3.tuple.Pair");
        }

        private String loggerFactory(MethodInvocationTree call, String host, String id) {
            var args = call.getArguments();
            String category;
            if (host.equals("com.mojang.logging.LogUtils") && id.equals("getLogger") && args.isEmpty()) {
                category = quoted(call, owner.getQualifiedName().toString());
            } else if (host.equals("org.slf4j.LoggerFactory") && id.equals("getLogger") && args.size() == 1) {
                var value = args.getFirst();
                if (value instanceof MemberSelectTree literal && literal.getIdentifier().contentEquals("class")
                    && symbol(literal.getExpression()) instanceof TypeElement cls)
                    category = quoted(value, elements.getBinaryName(cls).toString());
                else if (type(value).toString().equals("java.lang.String")) category = expr(value);
                else throw error(call, "Unsupported logger category");
            } else return null;
            imports.addAll(List.of("std.io", "std.io.logging", "std.system"));
            return "std.io.logging.logger(" + category + ", std.system.stderr())";
        }

        // Split literal placeholders here. Generated calls never parse a format string.
        private String logCall(MethodInvocationTree call, String id, ExpressionTree target) {
            var values = call.getArguments();
            String receiver = expr(target);
            if (values.isEmpty() && id.equals("getName")) return receiver + ".name";
            for (String level : List.of("trace", "debug", "info", "warn", "error")) {
                String output = receiver + "." + (level.equals("warn") ? "warning" : level);
                if (values.isEmpty() && id.equals("is" + Character.toUpperCase(level.charAt(0)) + level.substring(1) + "Enabled"))
                    return output + ".enabled";
                if (!id.equals(level) || values.isEmpty()) continue;
                imports.addAll(List.of("std.io", "std.io.logging"));
                var parts = new ArrayList<String>();
                parts.add(output);
                var message = values.getFirst();
                if (values.size() == 1 && type(message).toString().equals("java.lang.String")) parts.add(expr(message));
                else {
                    if (!(message instanceof LiteralTree literal) || !(literal.getValue() instanceof String template) || template.contains("\\{}"))
                        throw error(message, "Unsupported logging template");
                    String[] fragments = template.split("\\{\\}", -1);
                    if (fragments.length != values.size()) throw error(call, "Logging argument count or exception payload");
                    parts.add(quoted(message, fragments[0]));
                    for (int i = 1; i < values.size(); i++) {
                        var value = values.get(i);
                        parts.add(printValue(value));
                        if (!fragments[i].isEmpty()) parts.add(quoted(message, fragments[i]));
                    }
                }
                return "discard std.io.println(" + String.join(", ", parts) + ")";
            }
            throw error(call, "Unmapped call org.slf4j.Logger." + id);
        }

        private String guavaFactory(MethodInvocationTree call, ExecutableElement method, String host, String id) {
            var values = call.getArguments();
            String kind = collection(type(call));
            if (kind.isEmpty()) return null;
            boolean factory = switch (host) {
                case "com.google.common.collect.Lists" -> id.equals("newArrayList");
                case "com.google.common.collect.Maps" -> id.equals("newHashMap");
                case "com.google.common.collect.Sets" -> id.equals("newHashSet");
                case "com.google.common.collect.ImmutableList", "com.google.common.collect.ImmutableSet",
                     "com.google.common.collect.ImmutableMap" -> id.equals("copyOf");
                default -> false;
            };
            if (!factory) return null;
            if (values.isEmpty()) return factory(call, type(call), List.of());
            var source = values.getFirst();
            boolean array = type(source).getKind() == TypeKind.ARRAY;
            if (method.isVarArgs() && !(array && values.size() == 1
                && mirrors.isAssignable(type(source), ((ExecutableType) type(call.getMethodSelect())).getParameterTypes().getFirst())))
                return factory(call, type(call), values.stream().map(this::expr).toList());
            String from = collection(type(source));
            if (values.size() != 1 || (!array && from.isEmpty() && !range(type(source)))) throw error(call, "Unsupported collection copy source");
            return copyCollection(call, type(call), expr(source));
        }

        private String copyCollection(Tree site, TypeMirror target, String source) {
            String insert = switch (collection(target)) {
                case "vector", "deque" -> "j_copy.push_back(j_item)";
                case "hash_set", "set" -> "discard j_copy.insert(j_item)";
                case "hash_map", "map" -> "discard j_copy.put(j_item.first, j_item.second)";
                default -> throw error(site, "Unsupported collection copy");
            };
            return "do { val j_source = " + source + "; val j_copy = " + typeName(site, target)
                + "(); for (j_item in j_source) { " + insert + " }; j_copy }";
        }

        private String immutableBuilder(MethodInvocationTree call, ExpressionTree builder) {
            var entries = new ArrayDeque<List<? extends ExpressionTree>>();
            String kind = collection(type(call));
            while (builder instanceof MethodInvocationTree step && symbol(step) instanceof ExecutableElement operation) {
                String id = operation.getSimpleName().toString();
                if (operation.getModifiers().contains(STATIC)) {
                    if (!id.equals("builder") || !step.getArguments().isEmpty()
                        || !operation.getEnclosingElement().equals(((DeclaredType) type(call)).asElement())
                        || (step.getMethodSelect() instanceof MemberSelectTree select && !(symbol(select.getExpression()) instanceof TypeElement))) break;
                    var values = new ArrayList<String>();
                    for (var group : entries) for (var value : group) values.add(expr(value));
                    return factory(call, type(call), values);
                }
                if (!(step.getMethodSelect() instanceof MemberSelectTree access) || operation.isVarArgs()) break;
                boolean map = kind.equals("hash_map");
                if (!id.equals(map ? "put" : "add") || step.getArguments().size() != (map ? 2 : 1)) break;
                entries.addFirst(step.getArguments());
                builder = access.getExpression();
            }
            throw error(call, "Unsupported shared collection builder");
        }

        private static final String SERIAL = "com.mojang.serialization.";
        private static final String FIXERS = "com.mojang.datafixers.";
        private static final String BUILDER = SERIAL + "codecs.RecordCodecBuilder";
        private static final String REFERENCE = FIXERS + "DSL.TypeReference";
        private static final String CODEC = SERIAL + "Codec";
        private static final String MAP_CODEC = SERIAL + "MapCodec";

        private boolean dfuBase(TypeElement cls) {
            if (externalDfu) return false;
            String host = cls.getQualifiedName().toString();
            return host.equals(REFERENCE) || host.equals(FIXERS + "DataFix") || host.equals(FIXERS + "schemas.Schema");
        }

        private String nativeDfu(String host) {
            if (externalDfu) return null;
            return switch (host) {
                case CODEC, SERIAL + "codecs.PrimitiveCodec", SERIAL + "codecs.UnboundedMapCodec" -> "codec";
                case BUILDER -> "record_field";
                case FIXERS + "types.Type", FIXERS + "types.templates.TypeTemplate" -> "type_template";
                case MAP_CODEC -> "map_codec";
                case SERIAL + "DataResult" -> "data_result";
                case SERIAL + "Dynamic", SERIAL + "OptionalDynamic", SERIAL + "DynamicLike", FIXERS + "Typed" -> "dynamic_value";
                case FIXERS + "DataFix" -> "data_fix";
                case FIXERS + "DataFixer" -> "data_fixer";
                case FIXERS + "schemas.Schema" -> "schema";
                case FIXERS + "TypeRewriteRule" -> "rewrite_rule";
                case REFERENCE -> "type_reference";
                default -> null;
            };
        }

        private String dfuType(Tree site, DeclaredType type, String target, Captures captures) {
            needsDfu = true;
            if (target.equals("record_field") || type.asElement().toString().equals(SERIAL + "codecs.UnboundedMapCodec")) {
                if (type.getTypeArguments().size() != 2) throw error(site, "Raw generic type " + type);
                String parameters = type.getTypeArguments().stream().map(t -> typeName(site, t, captures)).collect(Collectors.joining(", ", "<", ">"));
                if (target.equals("record_field")) return "j_dfu.record_field" + parameters;
                imports.add("std.collections");
                return "j_dfu.codec<hash_map" + parameters + ">";
            }
            if (!Set.of("codec", "map_codec", "data_result").contains(target)) return "j_dfu." + target;
            if (type.getTypeArguments().size() != 1) throw error(site, "Raw generic type " + type);
            var arg = type.getTypeArguments().getFirst();
            if (captures == null && arg instanceof WildcardType wildcard && !target.equals("data_result")) {
                if (wildcard.getExtendsBound() == null) return "j_dfu.any_" + target;
                String view = target.equals("codec") ? "decoder" : "map_decoder";
                return "j_dfu." + view + "<" + typeName(site, wildcard.getExtendsBound()) + ">";
            }
            return "j_dfu." + target + "<" + typeName(site, arg, captures) + ">";
        }

        private boolean codecConstant(Element field) {
            return !externalDfu && field instanceof VariableElement && field.getEnclosingElement() instanceof TypeElement cls
                && cls.getQualifiedName().contentEquals(CODEC);
        }

        private String primitiveCodec(Tree site, Element field) {
            needsDfu = true;
            if (field.getSimpleName().contentEquals("PASSTHROUGH")) return "j_dfu.passthrough()";
            if (!Set.of("BOOL", "BYTE", "SHORT", "INT", "LONG", "FLOAT", "DOUBLE", "STRING").contains(field.getSimpleName().toString()))
                throw error(site, "Unsupported codec constant " + field);
            return "j_dfu.primitive<" + singleTypeArgument(site, field.asType()) + ">()";
        }

        private String singleTypeArgument(Tree site, TypeMirror container) {
            if (!(container instanceof DeclaredType type) || type.getTypeArguments().size() != 1)
                throw error(site, "Expected one type argument in " + container);
            return typeName(site, type.getTypeArguments().getFirst());
        }

        private String typedCallback(ExpressionTree callback) {
            var target = functionalTarget(callback);
            var signature = descriptor(callback, target);
            return functionType(callback, signature, null);
        }

        // Lower the applicative expression as a unit. The group and apply must
        // use the same builder instance. Evaluate each field and getter once.
        private String recordCodec(MethodInvocationTree call, boolean asCodec) {
            if (call.getArguments().size() != 1 || !(call.getArguments().getFirst() instanceof LambdaExpressionTree lambda)
                || lambda.getParameters().size() != 1) throw error(call, "Unsupported record builder");
            Tree body = lambda.getBody();
            if (body instanceof BlockTree block && block.getStatements().size() == 1
                && block.getStatements().getFirst() instanceof ReturnTree ret) body = ret.getExpression();
            var instance = symbol(lambda.getParameters().getFirst());
            if (!(body instanceof MethodInvocationTree apply) || apply.getArguments().size() != 2
                || !(apply.getMethodSelect() instanceof MemberSelectTree end) || !end.getIdentifier().contentEquals("apply")
                || !instance.equals(symbol(apply.getArguments().getFirst()))
                || !(end.getExpression() instanceof MethodInvocationTree group)
                || !(group.getMethodSelect() instanceof MemberSelectTree start) || !start.getIdentifier().contentEquals("group")
                || !instance.equals(symbol(start.getExpression()))) throw error(call, "Unsupported record builder group");
            String result = singleTypeArgument(call, type(call));
            var code = new StringBuilder("do { ");
            var read = new StringJoiner(", ", "j_create(", ")");
            var write = new StringBuilder();
            int index = 0;
            for (var part : group.getArguments()) {
                if (!(type(part) instanceof DeclaredType field) || !field.asElement().toString().equals(BUILDER))
                    throw error(part, "Unsupported record builder field " + part.getKind());
                String key = "j_field_" + index++;
                code.append("val ").append(key).append(" = ").append(expr(part)).append("; ");
                read.add(key + ".read(j_node)");
                write.append(key).append(".write(j_out, j_value); ");
            }
            var constructor = apply.getArguments().getLast();
            code.append("val j_create: ").append(typedCallback(constructor)).append(" = ").append(expr(constructor)).append("; ");
            code.append("j_dfu.map_codec<").append(result).append(">({ j_node -> ").append(read)
                .append(" }, { j_out, j_value -> ").append(write).append("})");
            return code + (asCodec ? ".codec_value() }" : " }");
        }

        private boolean remainder(ExpressionTree tree) {
            return tree instanceof MethodInvocationTree finder && symbol(finder) instanceof ExecutableElement method
                && method.getEnclosingElement().toString().equals(FIXERS + "DSL") && method.getSimpleName().contentEquals("remainderFinder");
        }

        private String templateCall(MethodInvocationTree call, String id) {
            var values = call.getArguments();
            if (Set.of("string", "intType", "longType", "byteType", "shortType", "doubleType", "floatType", "bool", "remainderType", "emptyPartType").contains(id)
                && values.isEmpty()) return "j_dfu.type_template(\"" + id + "\")";
            if (id.equals("constType") && values.size() == 1) return "j_dfu.type_template(\"constant\").append(" + expr(values.getFirst()) + ")";
            if (!type(call).toString().equals(FIXERS + "types.templates.TypeTemplate"))
                throw error(call, "Unmapped call " + FIXERS + "DSL." + id);
            String result = "j_dfu.type_template(\"" + id + "\")";
            if (id.equals("fields") || id.equals("optionalFields")) {
                int index = 0;
                for (; index + 1 < values.size(); index += 2) {
                    if (!type(values.get(index)).toString().equals("java.lang.String")) throw error(call, "Unsupported template key");
                    result += ".append(j_dfu.type_template(\"field\", " + expr(values.get(index)) + ").append(" + expr(values.get(index + 1)) + "))";
                }
                if (index < values.size()) {
                    if (!type(values.get(index)).toString().equals(FIXERS + "types.templates.TypeTemplate"))
                        throw error(call, "Unsupported template remainder");
                    result += ".append(" + expr(values.get(index)) + ")";
                }
                return result;
            }
            if (Set.of("field", "named").contains(id) && values.size() == 2)
                return "j_dfu.type_template(\"" + id + "\", " + expr(values.getFirst()) + ").append(" + expr(values.getLast()) + ")";
            if (!Set.of("emptyPart", "remainder", "list", "compoundList", "optional", "and", "or", "allWithRemainder").contains(id))
                throw error(call, "Unmapped call " + FIXERS + "DSL." + id);
            for (var value : values) {
                if (!type(value).toString().equals(FIXERS + "types.templates.TypeTemplate")) throw error(call, "Unsupported template argument");
                result += ".append(" + expr(value) + ")";
            }
            return result;
        }

        private String dfuCall(MethodInvocationTree call, ExecutableElement method, String host, String id) {
            boolean factory = method.getModifiers().contains(STATIC);
            var access = call.getMethodSelect() instanceof MemberSelectTree select ? select.getExpression() : null;
            if (factory && access != null && !(symbol(access) instanceof TypeElement)) throw error(call, "Static call through an instance");
            needsDfu = true;
            var values = call.getArguments();
            int count = values.size();
            if (host.equals(BUILDER) && (id.equals("create") || id.equals("mapCodec"))) return recordCodec(call, id.equals("create"));
            String target = factory ? "" : access == null ? "this" : expr(access);
            if (host.equals(MAP_CODEC) && id.equals("forGetter") && count == 1)
                return typeName(call, type(call)) + "(" + target + ", " + expr(values.getFirst()) + ")";
            if (host.equals(REFERENCE) && id.equals("in") && count == 1)
                return "j_dfu.resolve_reference(" + target + ", " + expr(values.getFirst()) + ")";
            if (host.equals(FIXERS + "DSL")) return templateCall(call, id);
            if (host.equals(FIXERS + "Typed") && count > 0 && remainder(values.getFirst())) {
                if (id.equals("get") && count == 1) return target;
                if (id.equals("update") && count == 2)
                    return "j_dfu.update_remainder(" + target + ", " + expr(values.getLast()) + ")";
            }
            String args = values.stream().map(this::expr).collect(Collectors.joining(", ", "(", ")"));
            if (host.equals(CODEC) || host.equals(MAP_CODEC)) {
                if (factory) {
                    if (id.equals("string") && count == 2) return "j_dfu.string_codec" + args;
                    if (id.equals("sizeLimitedString") && count == 1) return "j_dfu.string_codec(0, " + expr(values.getFirst()) + ")";
                    if (id.equals("withAlternative") && count == 2)
                        return expr(values.getFirst()) + ".with_alternative(" + expr(values.getLast()) + ")";
                    if (id.equals("unboundedMap") && count == 2) return "j_dfu.unbounded_map" + args;
                    if (Set.of("intRange", "floatRange", "doubleRange").contains(id) && count == 2)
                        return "j_dfu.range_codec<" + singleTypeArgument(call, type(call)) + ">" + args;
                    if (id.equals("lazyInitialized") && count == 1) return "j_dfu.lazy_codec<" + singleTypeArgument(call, type(call)) + ">" + args;
                    if ((id.equals("unit") || id.equals("unitCodec")) && count == 1) {
                        boolean supplier = method.getParameters().getFirst().asType().toString().startsWith("java.util.function.Supplier<");
                        return "j_dfu.unit_" + (supplier ? "supplier" : "value") + "<" + singleTypeArgument(call, type(call)) + ">" + args
                            + (id.equals("unitCodec") ? ".codec_value()" : "");
                    }
                    if (id.equals("list") && (count == 1 || count == 3))
                        return expr(values.getFirst()) + ".list_of" + values.stream().skip(1).map(this::expr).collect(Collectors.joining(", ", "(", ")"));
                } else {
                    if (host.equals(CODEC) && (id.equals("dispatch") || id.equals("dispatchMap"))) {
                        String parameters = count == 2 ? "(\"type\", " + args.substring(1) : args;
                        return target + ".dispatch_map<" + singleTypeArgument(call, type(call)) + ">" + parameters
                            + (id.equals("dispatch") ? ".codec_value()" : "");
                    }
                    if (id.equals("withAlternative") && count == 1) return target + ".with_alternative" + args;
                    if (id.equals("codec") && count == 0) return target + ".codec_value()";
                    if (id.equals("fieldOf") && count == 1) return target + (host.equals(MAP_CODEC) ? ".codec_value()" : "") + ".field" + args;
                    if ((id.equals("optionalFieldOf") || id.equals("lenientOptionalFieldOf")) && count <= 2) {
                        String field = count == 1 ? ".optional_field" : ".default_field";
                        return target + field + (id.equals("optionalFieldOf") ? args : args.substring(0, args.length() - 1) + ", true)");
                    }
                    if (id.equals("listOf")) return target + ".list_of" + args;
                    if (id.equals("sizeLimitedListOf")) return target + ".list_of(0, " + expr(values.getFirst()) + ")";
                    if (id.equals("xmap")) return target + ".xmap<" + singleTypeArgument(call, type(call)) + ">" + args;
                    if (id.equals("validate")) return target + ".validate" + args;
                }
            } else if (host.equals(SERIAL + "DataResult")) {
                if (factory && count == 1 && (id.equals("success") || id.equals("error")))
                    return "j_dfu." + (id.equals("success") ? "success" : "failure") + "<" + singleTypeArgument(call, type(call)) + ">" + args;
                if (!factory && count == 0 && Set.of("result", "getOrThrow", "isSuccess", "isError").contains(id)) return target + "." + id + args;
                if (!factory && count == 1 && (id.equals("map") || id.equals("flatMap")))
                    return target + "." + id + "<" + singleTypeArgument(call, type(call)) + ">" + args;
            } else if (!factory && Set.of(SERIAL + "Dynamic", SERIAL + "DynamicLike", SERIAL + "OptionalDynamic").contains(host)) {
                if (Set.of("get", "set", "remove", "update", "renameField", "result", "read", "emptyMap", "emptyList",
                    "asString", "asBoolean", "asInt", "asLong", "asByte", "asShort", "asFloat", "asDouble",
                    "createString", "createBoolean", "createInt", "createLong", "createByte", "createShort", "createFloat", "createDouble").contains(id))
                    return target + "." + id + args;
            } else if (host.equals(FIXERS + "TypeRewriteRule") && factory) {
                if (id.equals("nop")) return "j_dfu.identity_rule()";
                if (id.equals("seq") && count == 1) return "j_dfu.sequence_rules" + args;
                if (id.equals("seq") && count >= 2 && values.stream().noneMatch(v -> type(v).getKind() == TypeKind.ARRAY)) {
                    String chain = expr(values.getFirst());
                    for (var next : values.subList(1, count)) chain += ".then(" + expr(next) + ")";
                    return chain;
                }
            } else if (!factory) {
                if (host.equals(FIXERS + "schemas.Schema") && id.equals("register")
                    && method.getParameters().getLast().asType().toString().startsWith("java.util.function.Function<"))
                    return target + ".register_named" + args;
                boolean supported = switch (host) {
                    case FIXERS + "DataFix" -> Set.of("getInputSchema", "getOutputSchema", "getVersionKey", "getRule", "makeRule", "writeFixAndRead").contains(id)
                        || (id.equals("fixTypeEverywhereTyped") && count <= 4 && !method.getParameters().getLast().asType().toString().equals("java.util.BitSet"));
                    case FIXERS + "schemas.Schema" -> Set.of("getType", "getParent", "getVersionKey", "getChoiceType", "registerEntities", "registerBlockEntities",
                        "registerTypes", "registerSimple", "registerType", "register", "resolveTemplate", "id").contains(id);
                    case FIXERS + "DataFixer" -> id.equals("getSchema") || id.equals("update");
                    case REFERENCE -> id.equals("typeName");
                    default -> false;
                };
                if (supported) return target + "." + id + args;
            }
            throw error(call, "Unmapped call " + host + "." + id);
        }

        private static final String BYTE_BUF = "io.netty.buffer.ByteBuf";
        private static final String UNPOOLED = "io.netty.buffer.Unpooled";

        private String bufferCall(Tree site, ExecutableElement method, String target, List<String> values) {
            needsNetty = true;
            String id = method.getSimpleName().toString();
            var params = method.getParameters().stream().map(p -> p.asType().toString()).toList();
            String args = "(" + String.join(", ", values) + ")";
            if (method.getEnclosingElement().toString().equals(UNPOOLED)) {
                if (id.equals("buffer") && params.stream().allMatch("int"::equals)) return "j_netty.byte_buf" + args;
                if ((id.equals("wrappedBuffer") || id.equals("copiedBuffer")) && params.equals(List.of("byte[]")))
                    return "j_netty.byte_buf" + args + (id.equals("copiedBuffer") ? ".copy()" : "");
                throw error(site, "Unsupported Unpooled factory " + id);
            }
            boolean direct = switch (id) {
                case "capacity", "maxCapacity", "clear", "duplicate", "retainedDuplicate", "refCnt", "readableBytes", "writableBytes",
                     "maxWritableBytes", "markReaderIndex", "markWriterIndex", "resetReaderIndex", "resetWriterIndex" -> params.isEmpty();
                case "slice", "retainedSlice", "copy", "readerIndex", "writerIndex", "setIndex", "readSlice", "readRetainedSlice",
                     "skipBytes", "writeZero", "retain", "release", "isReadable", "isWritable" -> params.stream().allMatch("int"::equals);
                case "ensureWritable" -> params.size() == 1;
                case "getBytes", "setBytes" -> params.get(1).equals("byte[]");
                case "readBytes", "writeBytes" -> Set.of("int", "byte[]", BYTE_BUF).contains(params.getFirst());
                default -> false;
            };
            if (direct) return target + "." + id + args;
            boolean little = id.endsWith("LE");
            String operation = little ? id.substring(0, id.length() - 2) : id;
            boolean indexed = operation.startsWith("get") || operation.startsWith("set");
            boolean reading = operation.startsWith("get") || operation.startsWith("read");
            if (!indexed && !reading && !operation.startsWith("write")) throw error(site, "Unsupported ByteBuf operation " + id);
            String kind = operation.substring(indexed ? 3 : reading ? 4 : 5);
            int width = switch (kind) {
                case "Boolean", "Byte", "UnsignedByte" -> 1;
                case "Short", "UnsignedShort", "Char" -> 2;
                case "Medium", "UnsignedMedium" -> 3;
                case "Int", "UnsignedInt", "Float" -> 4;
                case "Long", "Double" -> 8;
                default -> throw error(site, "Unsupported ByteBuf operation " + id);
            };
            String layout = (indexed ? values.getFirst() + ", " : "") + width + ", " + little;
            if (kind.equals("Float") || kind.equals("Double")) imports.add("std.memory");
            if (reading) {
                String bits = target + (indexed ? ".get_bits(" : ".read_bits(") + layout + ")";
                return switch (kind) {
                    case "Boolean" -> "(" + bits + " != 0)";
                    case "Medium" -> "j_netty.medium(" + bits + ")";
                    case "Float" -> "bit_cast<float>(" + bits + " as uint32)";
                    case "Double" -> "bit_cast<double>(" + bits + ")";
                    default -> "(" + bits + " as " + typeName(site, method.getReturnType()) + ")";
                };
            }
            String value = values.getLast();
            String bits = switch (kind) {
                case "Boolean" -> "((" + value + ") ? 1 : 0) as uint64";
                case "Float" -> "bit_cast<uint32>(" + value + " as float) as uint64";
                case "Double" -> "bit_cast<uint64>(" + value + " as double)";
                default -> "(" + value + ") as uint64";
            };
            return target + (indexed ? ".set_bits(" : ".write_bits(") + layout + ", " + bits + ")";
        }

        private String classLiteral(Tree site, TypeMirror target) {
            adapters.add("j_types.jvav");
            imports.add("j_types");
            imports.add("std.collections");
            String binary, simple, canonical, check;
            boolean primitive = target.getKind().isPrimitive() || target.getKind() == TypeKind.VOID;
            boolean iface = false, enumeration = false;
            var parents = new LinkedHashSet<String>();
            if (primitive) {
                binary = simple = canonical = target.getKind().name().toLowerCase(Locale.ROOT);
                check = "false";
            } else if (target instanceof DeclaredType declared) {
                var cls = (TypeElement) declared.asElement();
                binary = elements.getBinaryName(cls).toString();
                simple = cls.getSimpleName().toString();
                canonical = cls.getQualifiedName().toString();
                iface = cls.getKind().isInterface();
                enumeration = cls.getKind() == ElementKind.ENUM;
                var pending = new ArrayDeque<TypeMirror>(mirrors.directSupertypes(target));
                while (!pending.isEmpty()) {
                    var next = pending.removeFirst();
                    if (next instanceof DeclaredType base && parents.add(elements.getBinaryName((TypeElement) base.asElement()).toString()))
                        pending.addAll(mirrors.directSupertypes(next));
                }
                if (iface) parents.add("java.lang.Object");
                if (canonical.equals("java.lang.Object")) check = "true";
                else if (!cls.getTypeParameters().isEmpty()) check = "j_types.erased(j_value)";
                else check = "j_value is " + typeName(site, target);
            } else throw error(site, "Unsupported class literal " + target);
            var result = new StringBuilder("do { val j_parents = vector<string>(); ");
            for (var parent : parents) result.append("j_parents.push_back(").append(quoted(site, parent)).append("); ");
            return result + "val j_test: (object) -> bool = { j_value -> " + check + " }; j_types.class_token("
                + quoted(site, binary) + ", " + quoted(site, simple) + ", " + quoted(site, canonical) + ", "
                + primitive + ", " + iface + ", " + enumeration + ", j_parents, j_test as object) }";
        }

        private String tokenCall(Tree site, String target, String id, List<String> values, TypeMirror result) {
            if (values.isEmpty() && Set.of("getName", "getSimpleName", "getCanonicalName", "isInterface", "isEnum", "isPrimitive").contains(id))
                return target + "." + id + "()";
            if (values.size() == 1) {
                String value = values.getFirst();
                if (id.equals("cast")) return target + ".checked<" + typeName(site, result) + ">(" + value + " as object)";
                if (id.equals("isInstance")) return target + ".isInstance(" + (value.equals("null") ? value : value + " as object") + ")";
                if (id.equals("equals") || id.equals("isAssignableFrom")) return target + "." + id + "(" + value + ")";
            }
            throw error(site, "Unmapped call java.lang.Class." + id);
        }

        private static final String UUID = "java.util.UUID";
        private static final String PATH = "java.nio.file.Path";
        private static final String PATHS = "java.nio.file.Paths";
        private static final String FILES = "java.nio.file.Files";
        private static final String FUTURE = "java.util.concurrent.CompletableFuture";
        private static final String STAGE = "java.util.concurrent.CompletionStage";

        private static boolean javaType(TypeMirror type, String host) {
            return type instanceof DeclaredType t && t.asElement() instanceof TypeElement cls && cls.getQualifiedName().contentEquals(host);
        }

        private static boolean nullablePlatform(Element element) {
            if (!(element instanceof ExecutableElement method)) return false;
            String id = method.getSimpleName().toString();
            return switch (method.getEnclosingElement().toString()) {
                case "java.lang.Class" -> id.equals("cast");
                case "java.util.Map", "java.util.HashMap", "java.util.TreeMap", "java.util.EnumMap", "java.util.SortedMap", "java.util.NavigableMap" ->
                    id.equals("put") || id.equals("putIfAbsent") || id.equals("remove") && method.getParameters().size() == 1;
                case PATH -> Set.of("getParent", "getFileName", "getRoot").contains(id);
                case FUTURE -> Set.of("get", "join", "getNow").contains(id);
                default -> false;
            };
        }

        private String futureType(Tree site, DeclaredType type, Captures captures) {
            adapters.add("j_future.jvav");
            if (type.getTypeArguments().size() != 1) throw error(site, "Raw generic type " + type);
            var result = type.getTypeArguments().getFirst();
            if (result instanceof WildcardType && captures == null) return "j_future.completion";
            return "j_future.future<" + typeName(site, result, captures) + ">";
        }

        private static boolean platform(String host) {
            return switch (host) {
                case UUID, PATH, PATHS, FILES, FUTURE, STAGE -> true;
                default -> false;
            };
        }

        private String platformCall(Tree site, ExecutableElement method, String target, List<String> values, TypeMirror result) {
            String host = method.getEnclosingElement().toString();
            String id = method.getSimpleName().toString();
            int count = values.size();
            String args = "(" + String.join(", ", values) + ")";
            var parameters = method.getParameters();
            if (host.equals(UUID)) {
                adapters.add("j_uuid.jvav");
                if (method.getKind() == ElementKind.CONSTRUCTOR) return "j_uuid.from_bits" + args;
                if (id.equals("fromString")) return "j_uuid.parse_uuid" + args;
                if (id.equals("randomUUID")) return "j_uuid.random_uuid()";
                if (Set.of("version", "variant", "getMostSignificantBits", "getLeastSignificantBits", "toString", "hashCode", "compareTo", "equals").contains(id))
                    return target + "." + id + args;
            } else if (host.equals(PATH) || host.equals(PATHS) || host.equals(FILES)) {
                adapters.add("j_path.jvav");
                imports.add("std.io.filesystem");
                String first = count == 0 ? "" : values.getFirst();
                if ((id.equals("of") || host.equals(PATHS) && id.equals("get")) && javaType(parameters.getFirst().asType(), "java.lang.String")) {
                    if (count == 1) return "j_path.from_text" + args;
                    String rest = values.getLast();
                    if (!(site instanceof MethodInvocationTree call && count == 2 && type(call.getArguments().getLast()).getKind() == TypeKind.ARRAY)) {
                        var parts = new StringBuilder("do { val j_parts = vector<string>(); ");
                        imports.add("std.collections");
                        for (var part : values.subList(1, count)) parts.append("j_parts.push_back(").append(part).append("); ");
                        rest = parts + "j_parts }";
                    }
                    return "j_path.of_parts(" + first + ", " + rest + ")";
                }
                if (host.equals(FILES) && count == 1) {
                    return switch (id) {
                        case "exists" -> first + ".exists()";
                        case "isRegularFile" -> first + ".is_file()";
                        case "isDirectory" -> first + ".is_directory()";
                        case "size" -> "(" + first + ".info().size as int64)";
                        case "readString" -> first + ".read_text()";
                        case "createDirectories" -> "j_path.create_directories" + args;
                        default -> throw error(site, "Unmapped call " + host + "." + id);
                    };
                }
                if (host.equals(FILES) && id.equals("writeString") && count == 2) return "j_path.write_string" + args;
                if (host.equals(PATH) && count == 0) {
                    return switch (id) {
                        case "toString" -> target + ".text";
                        case "isAbsolute" -> target + ".is_absolute()";
                        case "getParent" -> "j_path.parent(" + target + ")";
                        case "getRoot" -> "j_path.root(" + target + ")";
                        case "getFileName" -> "j_path.file_name(" + target + ")";
                        case "getNameCount" -> "(j_path.names(" + target + ").size() as int)";
                        case "normalize" -> "j_path.normalize(" + target + ")";
                        case "toAbsolutePath" -> "j_path.absolute(" + target + ")";
                        default -> throw error(site, "Unmapped call " + host + "." + id);
                    };
                }
                if (host.equals(PATH) && id.equals("subpath")) return "j_path.subpath(" + target + ", " + String.join(", ", values) + ")";
                if (host.equals(PATH) && count == 1 && !method.isVarArgs()) {
                    String child = javaType(parameters.getFirst().asType(), "java.lang.String") ? "j_path.from_text(" + first + ")" : first;
                    String pair = target + ", " + child;
                    return switch (id) {
                        case "getName" -> "j_path.name_at(" + pair + ")";
                        case "resolve" -> "j_path.resolve(" + pair + ")";
                        case "resolveSibling" -> "j_path.sibling(" + pair + ")";
                        case "relativize" -> "j_path.relative(" + pair + ")";
                        case "startsWith", "endsWith" -> "j_path.matches(" + pair + ", " + id.equals("endsWith") + ")";
                        case "equals" -> "j_path.equal(" + pair + ")";
                        default -> throw error(site, "Unmapped call " + host + "." + id);
                    };
                }
            } else {
                adapters.add("j_future.jvav");
                if (method.getKind() == ElementKind.CONSTRUCTOR && count == 0) return typeName(site, result) + "()";
                if (id.equals("allOf") || id.equals("anyOf")) {
                    String combine = id.equals("allOf") ? "j_future.all_of" : "j_future.any_of";
                    if (count == 1 && site instanceof MethodInvocationTree call && type(call.getArguments().getFirst()).getKind() == TypeKind.ARRAY)
                        return combine + args;
                    imports.add("std.collections");
                    var packed = new StringBuilder("do { val j_tasks = vector<j_future.completion>(); ");
                    for (var task : values) packed.append("j_tasks.push_back(").append(task).append("); ");
                    return packed + combine + "(j_tasks) }";
                }
                boolean asyncArity = count == 1 || count == 2;
                if ((count == 1 && (id.equals("completedFuture") || id.equals("completedStage"))) || (asyncArity && id.equals("supplyAsync"))) {
                    String operation = id.equals("supplyAsync") ? "supply" : "completed";
                    return "j_future." + operation + "<" + singleTypeArgument(site, result) + ">" + args;
                }
                if (asyncArity && id.equals("runAsync")) return "j_future.run" + args;
                if (asyncArity && (id.equals("thenAcceptAsync") || id.equals("thenRunAsync"))) return target + "." + id + args;
                if (count == 2 && id.equals("thenCombine") && site instanceof MethodInvocationTree call)
                    return target + ".thenCombine<" + singleTypeArgument(site, type(call.getArguments().getFirst())) + ", " + singleTypeArgument(site, result) + ">" + args;
                if (count == 0 && id.equals("toCompletableFuture")) return target;
                if (count == 0 && Set.of("join", "get").contains(id)) return target + ".join()";
                if (count == 0 && Set.of("isDone", "isCancelled", "isCompletedExceptionally").contains(id)) return target + "." + id + args;
                if (count == 1 && Set.of("complete", "cancel", "getNow", "thenAccept", "thenRun").contains(id)) return target + "." + id + args;
                if ((count == 1 && Set.of("thenApply", "thenCompose").contains(id)) || (asyncArity && id.equals("thenApplyAsync")))
                    return target + "." + id + "<" + singleTypeArgument(site, result) + ">" + args;
            }
            throw error(site, "Unmapped call " + host + "." + id);
        }

        private String platformInvocation(MethodInvocationTree call, ExecutableElement method, String host, String id) {
            boolean factory = method.getModifiers().contains(STATIC);
            var receiver = call.getMethodSelect() instanceof MemberSelectTree select ? select.getExpression() : null;
            if (factory && receiver != null && !(symbol(receiver) instanceof TypeElement)) throw error(call, "Static call through an instance");
            String target = factory ? "" : receiver == null ? "this" : expr(receiver);
            if (host.equals(FUTURE) && Set.of("failedFuture", "failedStage", "completeExceptionally").contains(id)
                && call.getArguments().size() == 1 && call.getArguments().getFirst() instanceof NewClassTree creation) {
                adapters.add("j_future.jvav");
                String message = exceptionMessage(creation);
                if (factory) return "do { " + message + "j_future.failed<" + singleTypeArgument(call, type(call)) + ">() }";
                return "do { val j_failed = " + target + "; " + message + "j_failed.fail() }";
            }
            var values = new ArrayList<String>();
            for (var input : call.getArguments()) {
                if (id.equals("equals") && type(input).getKind() != TypeKind.NULL && !javaType(type(input), host))
                    throw error(input, "Unsupported equality argument for " + host);
                boolean nullable = Set.of("equals", "complete", "completedFuture", "completedStage", "getNow").contains(id);
                values.add(nullable ? optionalValue(input) : expr(input));
            }
            return platformCall(call, method, target, values, type(call));
        }


        private String invoke(MethodInvocationTree call, boolean ignored) {
            var method = (ExecutableElement) symbol(call);
            var cls = (TypeElement) method.getEnclosingElement();
            String id = method.getSimpleName().toString();
            var select = call.getMethodSelect();
            String host = cls.getQualifiedName().toString();
            if (host.equals("java.util.Iterator") && select instanceof MemberSelectTree member && (id.equals("hasNext") || id.equals("next")))
                return expr(member.getExpression()) + (id.equals("hasNext") ? ".has_next()" : ".next()");
            if (id.equals("iterator") && call.getArguments().isEmpty() && select instanceof MemberSelectTree member && javaType(type(call), "java.util.Iterator")) {
                var input = type(member.getExpression());
                if (stream(input) || range(input) || !collection(input).isEmpty()) {
                    ranges();
                    return "j_ranges.traversal<" + singleTypeArgument(call, type(call)) + ">.from(" + expr(member.getExpression()) + ").iterator()";
                }
            }
            if (host.equals("java.lang.Object") && id.equals("getClass")) {
                var input = select instanceof MemberSelectTree access ? access.getExpression() : null;
                var actual = input == null ? owner.asType() : type(input);
                if (actual instanceof DeclaredType declared && declared.asElement() instanceof TypeElement target && sourceType(target) && !target.getKind().isInterface()) {
                    String object = input == null ? "this" : expr(input);
                    if (target.getKind() == ElementKind.ENUM && plainEnum(target)) return "do { discard " + object + "; " + classLiteral(call, actual) + " }";
                    if (projections.needsClassToken(target)) return object + ".j_runtime_class()";
                }
            }
            if (host.equals("java.lang.Class") && select instanceof MemberSelectTree access && !method.getModifiers().contains(STATIC)) {
                var values = call.getArguments();
                if ((id.equals("cast") || id.equals("isInstance")) && (nullableValue(values.getFirst()) || values.getFirst().getKind() == Tree.Kind.NULL_LITERAL)) {
                    var input = values.getFirst();
                    String target = expr(access.getExpression());
                    if (input.getKind() == Tree.Kind.NULL_LITERAL) {
                        if (id.equals("isInstance")) return "do { discard " + target + "; false }";
                        return "do { discard " + target + "; val j_empty: " + optionalType(typeName(call, type(call))) + " = null; j_empty }";
                    }
                    String operation = tokenCall(call, "j_token", id, List.of("j_arg!!"), type(call));
                    return "do { val j_token = " + target + "; val j_arg = " + optionalValue(input) + "; "
                        + (id.equals("cast") ? "j_arg.has_value ? " + operation + " : null" : "j_arg.has_value && " + operation) + " }";
                }
                if (id.equals("getEnumConstants") && access.getExpression() instanceof MemberSelectTree literal && literal.getIdentifier().contentEquals("class")
                    && symbol(literal.getExpression()) instanceof TypeElement enumType && enumType.getKind() == ElementKind.ENUM && sourceType(enumType))
                    return enumHelper(call, enumType) + ".values()";
                if (id.equals("equals") && !javaType(type(values.getFirst()), host) && type(values.getFirst()).getKind() != TypeKind.NULL)
                    throw error(call, "Unsupported class equality argument");
                String result = tokenCall(call, expr(access.getExpression()), id, values.stream().map(x -> id.equals("equals") ? optionalValue(x) : expr(x)).toList(), type(call));
                if (id.equals("cast")) return "do { val j_cast: " + optionalType(typeName(call, type(call))) + " = " + result + "; j_cast }";
                return result;
            }
            if (host.equals("java.lang.StringBuilder") && select instanceof MemberSelectTree access) {
                String target = expr(access.getExpression());
                if (call.getArguments().isEmpty() && Set.of("length", "toString", "isEmpty").contains(id)) return target + "." + id + "()";
                if (id.equals("append") && call.getArguments().size() == 1) {
                    var arg = call.getArguments().getFirst();
                    String text = arg instanceof LiteralTree literal && literal.getValue() instanceof Character c ? quoted(arg, c.toString()) : printValue(arg);
                    return target + ".append(" + text + ")";
                }
            }
            if (platform(host)) return platformInvocation(call, method, host, id);
            if (host.equals(BYTE_BUF) || host.equals(UNPOOLED)) {
                if (host.equals(UNPOOLED) && select instanceof MemberSelectTree member && !(symbol(member.getExpression()) instanceof TypeElement))
                    throw error(call, "Static call through an instance");
                String target = host.equals(UNPOOLED) ? "" : select instanceof MemberSelectTree member ? expr(member.getExpression()) : "this";
                return bufferCall(call, method, target, call.getArguments().stream().map(this::expr).toList());
            }
            if (!externalDfu && (nativeDfu(host) != null || host.equals(FIXERS + "DSL"))) return dfuCall(call, method, host, id);
            if (host.equals("java.lang.Number") && select instanceof MemberSelectTree access && call.getArguments().isEmpty()
                && Set.of("intValue", "longValue", "shortValue", "byteValue", "doubleValue", "floatValue").contains(id))
                return "(" + expr(access.getExpression()) + " as " + typeName(call, type(call)) + ")";
            if (stream(cls.asType()) || (id.equals("stream") && host.equals("java.util.Arrays"))
                || (select instanceof MemberSelectTree access && (stream(type(access.getExpression()))
                    || (id.equals("stream") && (!collection(type(access.getExpression())).isEmpty() || range(type(access.getExpression())))))))
                return streamCall(call, method, id);
            boolean optional = Set.of("java.util.Optional", "java.util.OptionalInt", "java.util.OptionalLong", "java.util.OptionalDouble").contains(host);
            if (optional && !method.getModifiers().contains(STATIC)) return optionalCall(call, id);
            if (method.getModifiers().contains(STATIC)) {
                if (select instanceof MemberSelectTree access && !(symbol(access.getExpression()) instanceof TypeElement))
                    throw error(call, "Static call through an instance");
                if (host.equals("java.util.function.Function") && id.equals("identity")) return "{ j_value -> j_value }";
                if (host.equals("java.util.Comparator") && (id.equals("naturalOrder") || id.equals("reverseOrder"))) {
                    imports.add("std.collections");
                    String pair = id.equals("naturalOrder") ? "j_left, j_right" : "j_right, j_left";
                    return "{ " + pair + " -> collection_less(j_left, j_right) ? -1 : (collection_less(j_right, j_left) ? 1 : 0) }";
                }
                if (host.equals("java.util.Comparator") && Set.of("comparing", "comparingInt", "comparingLong", "comparingDouble").contains(id) && call.getArguments().size() == 1) {
                    imports.add("std.collections");
                    var key = call.getArguments().getFirst();
                    return "do { val j_key: " + typedCallback(key) + " = " + expr(key) + "; val j_order: " + typeName(call, type(call))
                        + " = { j_a, j_b -> val j_x = j_key(j_a); val j_y = j_key(j_b); collection_less(j_x, j_y) ? -1 : (collection_less(j_y, j_x) ? 1 : 0) }; j_order }";
                }
                if (generatedEnumMethod(method) && sourceType(cls)) {
                    String value = call.getArguments().isEmpty() ? "" : optionalValue(call.getArguments().getFirst());
                    return enumHelper(call, cls) + "." + id + "(" + value + ")";
                }
                if (optional) return optionalCall(call, id);
                if (pair(host) && id.equals("of") && call.getArguments().size() == 2)
                    return typeName(call, type(call)) + args(call, method, call.getArguments());
                if (host.startsWith("com.google.common.collect.")) {
                    String result = guavaFactory(call, method, host, id);
                    if (result != null) return result;
                }
                if (host.equals("org.slf4j.LoggerFactory") || host.equals("com.mojang.logging.LogUtils")) {
                    String result = loggerFactory(call, host, id);
                    if (result != null) return result;
                }
                if (host.equals("java.util.Collections") && id.equals("sort")) {
                    if (call.getArguments().size() == 1) {
                        imports.add("std.algorithm");
                        return "std.algorithm.stable_sort(" + expr(call.getArguments().getFirst()) + ")";
                    }
                    ranges();
                    return "j_ranges.sort_list(" + expr(call.getArguments().getFirst()) + ", " + expr(call.getArguments().getLast()) + ")";
                }
                if (host.equals("java.util.EnumSet")) {
                    if (id.equals("noneOf")) return "do { discard " + expr(call.getArguments().getFirst()) + "; " + typeName(call, type(call)) + "() }";
                    if (id.equals("allOf") && call.getArguments().getFirst() instanceof MemberSelectTree literal && literal.getIdentifier().contentEquals("class")
                        && symbol(literal.getExpression()) instanceof TypeElement clsType && sourceType(clsType))
                        return copyCollection(call, type(call), enumHelper(call, clsType) + ".values()");
                    if (id.equals("of") && call.getArguments().stream().noneMatch(a -> type(a).getKind() == TypeKind.ARRAY))
                        return factory(call, type(call), call.getArguments().stream().map(this::expr).toList());
                }
                if (id.equals("copyOf") && Set.of("java.util.Map", "java.util.List", "java.util.Set", "java.util.EnumSet").contains(host))
                    return copyCollection(call, type(call), expr(call.getArguments().getFirst()));
                if (host.equals("java.util.Map") && id.equals("entry")) return typeName(call, type(call)) + args(call, method, call.getArguments());
                if (collectionFactory(cls, id)) {
                    if (method.isVarArgs() && call.getArguments().stream().anyMatch(a -> type(a).getKind() == TypeKind.ARRAY))
                        throw error(call, "Unsupported collection factory array");
                    return factory(call, type(call), call.getArguments().stream().map(this::expr).toList());
                }
            } else if (select instanceof MemberSelectTree access) {
                var target = access.getExpression();
                if (host.equals("org.slf4j.Logger")) return logCall(call, id, target);
                if (host.startsWith("com.google.common.collect.Immutable") && host.endsWith(".Builder") && call.getArguments().isEmpty()
                    && (id.equals("build") || id.equals("buildOrThrow")) && !collection(type(call)).isEmpty()) return immutableBuilder(call, target);
                if (pair(host) || host.equals("java.util.Map.Entry") || !collection(type(target)).isEmpty() || range(type(target)) || callback(cls) || cls.getQualifiedName().contentEquals("java.lang.String")) {
                    String mapped = libraryCall(call, method, type(target), expr(target), call.getArguments().stream().map(this::expr).toList(), ignored);
                    if (mapped != null) return mapped;
                }
            }
            if (cls.getQualifiedName().contentEquals("java.lang.Math") && MATH.contains(id))
                return mathCall(call, method, argumentValues(call, method, call.getArguments()));
            if (cls.getQualifiedName().contentEquals("java.io.PrintStream") && (id.equals("println") || id.equals("print"))
                && select instanceof MemberSelectTree access && symbol(access.getExpression()) instanceof VariableElement out
                && out.getSimpleName().contentEquals("out") && out.getEnclosingElement().toString().equals("java.lang.System")) {
                imports.add("std.io");
                return id + "(" + String.join(", ", call.getArguments().stream().map(this::printValue).toList()) + ")";
            }
            String arguments = args(call, method, call.getArguments());
            if (cls.getQualifiedName().contentEquals("java.lang.Enum") && (id.equals("ordinal") || id.equals("name")))
                return enumProperty(call, id);
            checkSourceCall(call, method, cls, id);
            String receiver;
            if (method.getModifiers().contains(STATIC)) {
                receiver = staticOwner(call, cls);
            } else if (select instanceof MemberSelectTree access) {
                checkViewMember(access.getExpression(), method);
                receiver = expr(access.getExpression());
            } else receiver = receiver(call, cls);
            return receiver + "." + name(call, method.getSimpleName()) + methodArguments(call, method) + arguments;
        }

        private String literal(LiteralTree tree) {
            if (tree.getValue() == null) throw error(tree, "Unsupported literal " + tree.getKind());
            return constant(tree, tree.getValue());
        }

        private String quoted(Tree tree, String text) {
            if (text.chars().anyMatch(c -> c < 32 && c != '\n' && c != '\r' && c != '\t')) throw error(tree, "Unsupported control character");
            return "\"" + text.replace("\\", "\\\\").replace("\"", "\\\"").replace("\n", "\\n").replace("\r", "\\r").replace("\t", "\\t") + "\"";
        }

        private String selection(ExpressionTree subject, List<? extends CaseTree> cases, boolean value) {
            while (subject instanceof ParenthesizedTree group) subject = group.getExpression();
            boolean patterns = cases.stream().flatMap(c -> c.getLabels().stream()).anyMatch(label -> label instanceof PatternCaseLabelTree);
            boolean handlesNull = cases.stream().flatMap(c -> c.getLabels().stream()).anyMatch(label ->
                label instanceof ConstantCaseLabelTree c && c.getConstantExpression().getKind() == Tree.Kind.NULL_LITERAL);
            boolean optional = handlesNull && nullableValue(subject);
            if (handlesNull && !optional) throw error(subject, "Null label needs an optional subject");
            String selector = optional ? optionalValue(subject) : expr(subject);
            boolean enumeration = type(subject) instanceof DeclaredType t && t.asElement().getKind() == ElementKind.ENUM;
            String fallback = null;
            String indent = "    ".repeat(depth);
            boolean stateful = enumeration && sourceType(((DeclaredType) type(subject)).asElement())
                && !plainEnum((TypeElement) ((DeclaredType) type(subject)).asElement());
            boolean conditions = patterns || handlesNull || stateful;
            boolean exhaustiveStateful = stateful && value && !patterns && !handlesNull
                && cases.stream().flatMap(c -> c.getLabels().stream()).noneMatch(l -> l instanceof DefaultCaseLabelTree);
            String matchHeader = conditions ? (value ? "do " : "") + "{ val j_subject = " + selector + "; match {" : "match (" + selector + ") {";
            var arms = new StringJoiner("\n", matchHeader + "\n", "\n" + indent + (conditions ? "} }" : "}"));
            for (var branch : cases) {
                if (branch.getCaseKind() != CaseTree.CaseKind.RULE) throw error(branch, "Unsupported switch fallthrough");
                var labels = new StringJoiner(", ");
                String bindings = "";
                boolean isDefault = false;
                for (var label : branch.getLabels()) {
                    if (label instanceof DefaultCaseLabelTree) {
                        isDefault = true;
                    } else if (label instanceof PatternCaseLabelTree p) {
                        var plan = pattern(branch, type(subject), p.getPattern(), optional, branch.getGuard());
                        labels.add(plan.test());
                        bindings = plan.bindings();
                    } else if (label instanceof ConstantCaseLabelTree constant) {
                        if (constant.getConstantExpression().getKind() == Tree.Kind.NULL_LITERAL) labels.add("j_subject == null");
                        else {
                            String prefix = !conditions ? "" : optional ? "j_subject.has_value && j_subject!! == " : "j_subject == ";
                            labels.add(prefix + expr(constant.getConstantExpression()));
                        }
                    } else throw error(label, "Unsupported switch pattern");
                }
                String code;
                if (value && branch.getBody() instanceof ExpressionTree expression) code = expr(expression);
                else {
                    int start = body.length();
                    int saved = depth;
                    try {
                        depth += 2;
                        if (branch.getBody() instanceof BlockTree block) {
                            var statements = block.getStatements();
                            if (value) {
                                if (statements.isEmpty() || !(statements.getLast() instanceof YieldTree yield))
                                    throw error(block, "Switch expression needs a final yield");
                                statements.subList(0, statements.size() - 1).forEach(this::statement);
                                line(expr(yield.getValue()));
                            } else statements.forEach(this::statement);
                        } else if (!value && branch.getBody() instanceof StatementTree st) statement(st);
                        else throw error(branch, "Unsupported switch arm");
                        code = (value ? "do " : "") + "{\n" + body.substring(start) + indent + "    }";
                    } finally {
                        body.setLength(start);
                        depth = saved;
                    }
                }
                if (!bindings.isEmpty()) code = (value ? "do " : "") + "{ " + bindings + code + " }";
                // javac has already established exhaustiveness for an enum expression.
                if (exhaustiveStateful && branch == cases.getLast()) isDefault = true;
                if (isDefault) fallback = code;
                else arms.add(indent + "    " + labels + " -> " + code);
            }
            if (fallback != null) arms.add(indent + "    else -> " + fallback);
            else if (value && conditions) throw error(subject, "Pattern expression needs a fallback");
            else if (enumeration) {
                if (!value) arms.add(indent + "    else -> {}");
            }
            return arms.toString();
        }

        private boolean classHandle(TypeMirror type) {
            if (!(type instanceof DeclaredType declared) || projected(declared)) return false;
            var cls = (TypeElement) declared.asElement();
            if (cls.getQualifiedName().contentEquals("java.lang.Object") || cls.getKind().isInterface()) return false;
            if (sourceType(cls)) return hierarchyType(type);
            return cls.getQualifiedName().contentEquals(BYTE_BUF);
        }

        // Jvav compares handles of the same concrete class by identity. Cast
        // only after a runtime check, and keep null distinct from a failed cast.
        private String referenceEquality(BinaryTree tree) {
            var left = tree.getLeftOperand();
            var right = tree.getRightOperand();
            var a = type(left);
            var b = type(right);
            if (a.getKind().isPrimitive() || b.getKind().isPrimitive()) {
                if (a.getKind().isPrimitive() && b.getKind().isPrimitive()) return null;
                var boxed = a.getKind().isPrimitive() ? b : a;
                try {
                    mirrors.unboxedType(boxed);
                    return operand(left) + (tree.getKind() == Tree.Kind.EQUAL_TO ? " == " : " != ") + operand(right);
                } catch (IllegalArgumentException ignored) {
                    throw error(tree, "Unsupported unboxing comparison");
                }
            }
            boolean tokens = javaType(a, "java.lang.Class") && javaType(b, "java.lang.Class");
            boolean same = tokens || mirrors.isSameType(a, b);
            if (tokens) {
                if (!nullableValue(left) && !nullableValue(right)) return (tree.getKind() == Tree.Kind.EQUAL_TO ? "" : "!") + "(" + expr(left) + " == " + expr(right) + ")";
            } else if (same && a instanceof DeclaredType declared && declared.asElement().getKind() == ElementKind.ENUM
                && sourceType(declared.asElement()) && plainEnum((TypeElement) declared.asElement())) {
                if (!nullableValue(left) && !nullableValue(right)) return null;
            } else if (same && a.getKind() == TypeKind.ARRAY) {
                if (!nullableValue(left) && !nullableValue(right))
                    return operand(left) + (tree.getKind() == Tree.Kind.EQUAL_TO ? " == " : " != ") + operand(right);
            } else if (same && classHandle(a)) {
                if (!nullableValue(left) && !nullableValue(right))
                    return operand(left) + (tree.getKind() == Tree.Kind.EQUAL_TO ? " == " : " != ") + operand(right);
            } else if (!(classHandle(a) && hierarchyType(b) || classHandle(b) && hierarchyType(a))) {
                throw error(tree, "Object identity comparison is unsupported");
            }
            boolean first = nullableValue(left);
            boolean second = nullableValue(right);
            String x = first ? "j_left!!" : "j_left";
            String y = second ? "j_right!!" : "j_right";
            String equal;
            if (same) equal = x + " == " + y;
            else {
                boolean useLeft = classHandle(a);
                String target = typeName(tree, useLeft ? a : b);
                String other = useLeft ? y : x;
                equal = other + " is " + target + " && (" + other + " as " + target + ") == " + (useLeft ? x : y);
            }
            if (second) equal = "j_right.has_value && (" + equal + ")";
            if (first) equal = second ? "(j_left == null ? j_right == null : (" + equal + "))" : "j_left.has_value && (" + equal + ")";
            String result = "do { val j_left = " + optionalValue(left) + "; val j_right = " + optionalValue(right) + "; " + equal + " }";
            return tree.getKind() == Tree.Kind.EQUAL_TO ? result : "!(" + result + ")";
        }

        private String binary(BinaryTree binary) {
            var left = binary.getLeftOperand();
            var right = binary.getRightOperand();
            if (binary.getKind() == Tree.Kind.CONDITIONAL_AND || binary.getKind() == Tree.Kind.CONDITIONAL_OR)
                return condition(binary).expression();
            if (binary.getKind() == Tree.Kind.PLUS && type(binary).toString().equals("java.lang.String")) {
                imports.add("std.io");
                return "std.io.format(" + printValue(left) + ", " + printValue(right) + ")";
            }
            if (binary.getKind() == Tree.Kind.UNSIGNED_RIGHT_SHIFT) {
                String bits = type(binary).getKind() == TypeKind.LONG ? "uint64" : "uint32";
                return "(((" + expr(left) + " as " + bits + ") >> (" + expr(right) + ")) as " + typeName(binary, type(binary)) + ")";
            }
            if (binary.getKind() == Tree.Kind.LEFT_SHIFT || binary.getKind() == Tree.Kind.RIGHT_SHIFT)
                return "((" + expr(left) + " as " + typeName(binary, type(binary)) + ") " + operator(binary) + " (" + expr(right) + "))";
            if (binary.getKind() == Tree.Kind.EQUAL_TO || binary.getKind() == Tree.Kind.NOT_EQUAL_TO) {
                var other = left.getKind() == Tree.Kind.NULL_LITERAL ? right : right.getKind() == Tree.Kind.NULL_LITERAL ? left : null;
                if (other != null && nullableValue(other))
                    return optionalValue(other) + (binary.getKind() == Tree.Kind.EQUAL_TO ? " == null" : " != null");
                String comparison = referenceEquality(binary);
                if (comparison != null) return comparison;
            }
            return operand(left) + " " + operator(binary) + " " + operand(right);
        }

        private String operand(ExpressionTree input) {
            // Java separates equality and ordering. Jvav groups both as comparisons.
            String value = expr(input);
            return switch (input.getKind()) {
                case AND, OR, XOR, EQUAL_TO, NOT_EQUAL_TO, LESS_THAN, GREATER_THAN, LESS_THAN_EQUAL, GREATER_THAN_EQUAL -> "(" + value + ")";
                default -> value;
            };
        }

        private boolean hierarchyType(TypeMirror t) {
            if (t instanceof TypeVariable variable) return hierarchyType(variable.getUpperBound());
            if (!(t instanceof DeclaredType declared)) return false;
            var cls = (TypeElement) declared.asElement();
            if (cls.getQualifiedName().contentEquals("java.lang.Object")) return true;
            if (!sourceType(cls)) return false;
            return switch (cls.getKind()) {
                case CLASS, INTERFACE, RECORD -> true;
                case ENUM -> !plainEnum(cls);
                default -> false;
            };
        }

        private boolean nullableValue(ExpressionTree tree) {
            if (tree instanceof AssignmentTree assignment) return nullableValue(assignment.getVariable());
            if (tree instanceof MethodInvocationTree invocation && nullablePlatform(symbol(invocation))) return true;
            if (tree instanceof ParenthesizedTree group) return nullableValue(group.getExpression());
            if (tree instanceof MethodInvocationTree call && nullFallback(call) && symbol(call).getEnclosingElement().toString().equals("java.util.Optional")) return true;
            if (tree instanceof MethodInvocationTree call && call.getMethodSelect() instanceof MemberSelectTree select
                && select.getIdentifier().contentEquals("get") && Set.of("hash_map", "map").contains(collection(type(select.getExpression()))))
                return true;
            if (!(tree instanceof IdentifierTree || tree instanceof MemberSelectTree || tree instanceof MethodInvocationTree)) return false;
            var element = symbol(tree);
            return nullable.contains(element);
        }

        private String assigned(Element target, ExpressionTree value) {
            if (target != null && !nullable.contains(target) && value.getKind() != Tree.Kind.NULL_LITERAL) {
                TypeMirror expected = target instanceof ExecutableElement method ? method.getReturnType() : target.asType();
                if ((stream(expected) || range(expected)) && (target.getKind() == ElementKind.FIELD || target.getKind() == ElementKind.METHOD
                    || target.getKind() == ElementKind.LOCAL_VARIABLE && (reassigned.contains(target) || delayed.contains(target))
                    || target.getKind() == ElementKind.PARAMETER && target.getEnclosingElement().getKind() == ElementKind.CONSTRUCTOR
                        && sourceType(target.getEnclosingElement().getEnclosingElement()) && !needsInference(expected))) {
                    ranges();
                    String item = stream(expected) ? streamElement(value, expected) : singleTypeArgument(value, expected);
                    return "j_ranges.traversal<" + item + ">.from(" + expr(value) + ")" + (stream(expected) ? ".as_sequence()" : "");
                }
            }
            return nullable.contains(target) ? optionalValue(value) : expr(value);
        }

        private String optionalValue(ExpressionTree tree) {
            if (tree.getKind() == Tree.Kind.NULL_LITERAL) return "null";
            if (tree instanceof ParenthesizedTree group) return "(" + optionalValue(group.getExpression()) + ")";
            if (tree instanceof ConditionalExpressionTree branch)
                return "(" + expr(branch.getCondition()) + " ? " + optionalValue(branch.getTrueExpression()) + " : " + optionalValue(branch.getFalseExpression()) + ")";
            return rawExpression(tree);
        }

        private String expr(ExpressionTree tree) {
            String result = rawExpression(tree);
            return nullableValue(tree) || delayedRead(tree) ? "(" + result + ")!!" : result;
        }

        private boolean delayedRead(ExpressionTree tree) {
            return ungroup(tree) instanceof IdentifierTree id && delayed.contains(symbol(id));
        }

        private String rawExpression(ExpressionTree tree) {
            return switch (tree) {
                case IdentifierTree id -> {
                    if (id.getName().contentEquals("this") || id.getName().contentEquals("super")) yield id.getName().toString();
                    var element = symbol(id);
                    if (element != null && element.getKind() == ElementKind.EXCEPTION_PARAMETER)
                        throw error(id, "Exception object is only supported for rethrow");
                    if (element == argsParameter) throw error(id, "Reading main arguments is unsupported");
                    var info = anonymous.get(owner);
                    if (info != null && info.captures().containsKey(element)) yield "this." + info.captures().get(element);
                    if (copiedParameters.contains(element)) yield "j_local_" + name(id, id.getName());
                    if (element.getKind().isField()) {
                        if (codecConstant(element)) yield primitiveCodec(id, element);
                        if (element instanceof VariableElement field && field.getConstantValue() != null && !sourceType(field.getEnclosingElement()))
                            yield constant(id, field.getConstantValue());
                        if (!(element.getEnclosingElement() instanceof TypeElement cls) || !available(id, cls, element)) throw error(id, "Unmapped field " + id);
                        if (element.getModifiers().contains(STATIC)) yield staticField(id, (VariableElement) element);
                        String field = fieldName(id, element);
                        if (!element.getEnclosingElement().equals(owner))
                            yield receiver(id, element.getEnclosingElement()) + "." + field;
                        yield field;
                    }
                    if (element instanceof TypeElement cls && sourceType(cls)) yield className(id, cls);
                    yield name(id, id.getName());
                }
                case LiteralTree value -> literal(value);
                case ParenthesizedTree group -> "(" + optionalValue(group.getExpression()) + ")";
                case BinaryTree b -> binary(b);
                case SwitchExpressionTree selection -> selection(selection.getExpression(), selection.getCases(), true);
                case AssignmentTree assignment -> localUpdate(assignment, assignment.getVariable(), false);
                case CompoundAssignmentTree assignment -> localUpdate(assignment, assignment.getVariable(), false);
                case UnaryTree u -> switch (u.getKind()) {
                    case PREFIX_INCREMENT, PREFIX_DECREMENT -> localUpdate(u, u.getExpression(), false);
                    case POSTFIX_INCREMENT, POSTFIX_DECREMENT -> localUpdate(u, u.getExpression(), true);
                    default -> operator(u) + "(" + expr(u.getExpression()) + ")";
                };
                case ConditionalExpressionTree c when ungroup(c.getCondition()) instanceof InstanceOfTree check && check.getPattern() instanceof DeconstructionPatternTree -> patternChoice(c, check);
                case ConditionalExpressionTree c -> conditionalValue(c);
                case InstanceOfTree test -> {
                    if (test.getPattern() != null) {
                        var input = test.getExpression();
                        var plan = pattern(test, type(input), test.getPattern(), nullableValue(input), null);
                        String result = plan.test();
                        if (test.getPattern() instanceof DeconstructionPatternTree)
                            result += " && do { " + plan.bindings() + "true }";
                        yield "do { val j_subject = " + optionalValue(input) + "; " + result + " }";
                    }
                    if (!hierarchyType(type(test.getExpression())) || !hierarchyType(type(test.getType())))
                        throw error(test, "Unsupported instanceof pattern or type");
                    String name = typeName(test, type(test.getType()));
                    if (nullableValue(test.getExpression()))
                        yield "do { val j_subject = " + optionalValue(test.getExpression()) + "; j_subject.has_value && j_subject!! is " + name + " }";
                    yield "(" + expr(test.getExpression()) + " is " + name + ")";
                }
                case TypeCastTree cast -> {
                    var from = type(cast.getExpression());
                    var to = type(cast);
                    if (!(to.getKind().isPrimitive() && from.getKind().isPrimitive()) && !(hierarchyType(to) && hierarchyType(from)))
                        throw error(cast, "Unsupported reference cast");
                    yield "(" + expr(cast.getExpression()) + " as " + typeName(cast, type(cast)) + ")";
                }
                case NewArrayTree array -> newArray(array);
                case ArrayAccessTree access -> expr(access.getExpression()) + "[(" + expr(access.getIndex()) + ") as usize]";
                case NewClassTree n -> {
                    var ctor = (ExecutableElement) symbol(n);
                    var cls = (TypeElement) ctor.getEnclosingElement();
                    if (n.getClassBody() != null) yield anonymousObject(n, ctor, cls);
                    if (cls.getQualifiedName().contentEquals("java.lang.StringBuilder") && (n.getArguments().isEmpty()
                        || javaType(type(n.getArguments().getFirst()), "java.lang.String") || type(n.getArguments().getFirst()).getKind() == TypeKind.INT))
                        yield typeName(n, type(n)) + args(n, ctor, n.getArguments());
                    if (cls.getQualifiedName().contentEquals("java.lang.Object")) {
                        adapters.add("j_types.jvav");
                        yield "(j_types.identity() as object)";
                    }
                    if (cls.getQualifiedName().contentEquals("java.lang.String") && n.getArguments().isEmpty()) yield "\"\"";
                    if (cls.getQualifiedName().contentEquals("java.lang.String") && n.getArguments().size() == 1 && javaType(type(n.getArguments().getFirst()), "java.lang.String"))
                        yield expr(n.getArguments().getFirst());
                    if (platform(cls.getQualifiedName().toString()))
                        yield platformCall(n, ctor, null, n.getArguments().stream().map(this::expr).toList(), type(n));
                    if (!collection(type(n)).isEmpty())
                        yield constructCollection(n, type(n), ctor, n.getArguments().stream().map(this::expr).toList());
                    if (pair(cls.getQualifiedName().toString()) && n.getArguments().size() == 2)
                        yield typeName(n, type(n)) + args(n, ctor, n.getArguments());
                    if (!available(n, cls, ctor)) throw error(n, "Unmapped constructor " + cls.getQualifiedName());
                    String arguments = args(n, ctor, n.getArguments());
                    if (inner(cls)) {
                        var enclosing = n.getEnclosingExpression();
                        String outer = enclosing == null ? receiver(n, cls.getEnclosingElement()) : expr(enclosing);
                        arguments = "(" + outer + (n.getArguments().isEmpty() ? "" : ", ") + arguments.substring(1);
                    }
                    if (!ctor.getTypeParameters().isEmpty()) throw error(n, "Generic constructor");
                    yield typeName(n, type(n)) + arguments;
                }
                case MemberSelectTree field -> {
                    if (field.getIdentifier().contentEquals("class")) yield classLiteral(field, type(field.getExpression()));
                    var element = symbol(field);
                    if (codecConstant(element)) {
                        if (!(symbol(field.getExpression()) instanceof TypeElement)) throw error(field, "Static field through an instance");
                        yield primitiveCodec(field, element);
                    }
                    if (field.getIdentifier().contentEquals("length") && type(field.getExpression()).getKind() == TypeKind.ARRAY)
                        yield "(" + expr(field.getExpression()) + ".size() as int)";
                    if (field.getIdentifier().contentEquals("this")) yield receiver(field, symbol(field.getExpression()));
                    if (field.getIdentifier().contentEquals("super")) {
                        var base = symbol(field.getExpression());
                        if (base.getKind() != ElementKind.INTERFACE || !sourceType(base)) throw error(field, "Unsupported qualified super");
                        yield "super<" + className(field, (TypeElement) base) + ">";
                    }
                    if (element instanceof TypeElement cls && sourceType(cls)) yield className(field, cls);
                    if (element instanceof VariableElement value && value.getConstantValue() != null && symbol(field.getExpression()) instanceof TypeElement
                        && !sourceType(value.getEnclosingElement())) yield constant(field, value.getConstantValue());
                    if (element == null || !(element.getEnclosingElement() instanceof TypeElement cls) || !available(field, cls, element))
                        throw error(field, "Unmapped member " + field);
                    if (element instanceof VariableElement v && v.getModifiers().contains(STATIC)) yield staticField(field, v);
                    checkViewMember(field.getExpression(), element);
                    yield expr(field.getExpression()) + "." + fieldName(field, element);
                }
                case MethodInvocationTree method -> invoke(method, false);
                case LambdaExpressionTree lambda -> lambda(lambda);
                case MemberReferenceTree reference -> methodReference(reference);
                default -> throw error(tree, "Unsupported expression " + tree.getKind());
            };
        }
    }
}
