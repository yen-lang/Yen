# YEN Language Syntax Guide

Complete syntax reference for the YEN programming language.

## Comments

```yen
// Single-line comment

/*
 * Multi-line comment
 */
```

## Variables

### Mutable Variables

```yen
var x = 10;
var name = "Alice";
var items = [1, 2, 3];
```

### Immutable Variables

```yen
let constant = 42;
let pi = 3.14159;
```

### Type Annotations

```yen
var age: int = 25;
var price: float = 19.99;
var name: string = "Bob";
```

## Data Types

### Primitives

```yen
// Integers
var i: int = 42;

// Floats
var f: float = 3.14;

// Booleans
var flag: bool = true;

// Strings
var text: string = "Hello";
```

### Sized Numbers

```yen
var a: i8 = -5;      // i8, i16, i32, i64 (int = i64)
var b: u8 = 255;     // u8, u16, u32, u64
var c: f32 = 1.5;    // f32, f64 (float = f64)
var d = b as int;    // explicit conversion
```

Narrowing conversions require `as`. Integer literals adopt the type of the
other operand (`b + 1` is a `u8`).

### Collections

```yen
// Lists
var numbers = [1, 2, 3, 4, 5];
var mixed = [1, "two", 3.0, true];

// Maps (dictionaries)
var person = {
    "name": "Alice",
    "age": 30
};
```

## Operators

### Arithmetic

```yen
var sum = a + b;          // Addition
var diff = a - b;         // Subtraction
var product = a * b;      // Multiplication
var quotient = a / b;     // Division
var remainder = a % b;    // Modulo
var power = a ** b;       // Exponentiation
```

### Comparison

```yen
a == b    // Equal
a != b    // Not equal
a < b     // Less than
a <= b    // Less than or equal
a > b     // Greater than
a >= b    // Greater than or equal
```

### Logical

```yen
a && b    // Logical AND
a || b    // Logical OR
!a        // Logical NOT
```

### Bitwise

```yen
a & b     // Bitwise AND
a | b     // Bitwise OR
a ^ b     // Bitwise XOR
~a        // Bitwise NOT
a << b    // Left shift
a >> b    // Right shift
```

### Compound Assignment

```yen
x += 5;   // x = x + 5
x -= 3;   // x = x - 3
x *= 2;   // x = x * 2
x /= 4;   // x = x / 4
```

## Control Flow

### If-Else

```yen
if (condition) {
    // code
} else if (other_condition) {
    // code
} else {
    // code
}
```

### Loops

```yen
// While loop
while (condition) {
    // code
}

// Infinite loop
loop {
    if (done) break;
}

// For-in loop
for item in collection {
    // code
}

// Range-based for loop
for i in 0..10 {
    // i = 0, 1, 2, ..., 9
}

for i in 0..=10 {
    // i = 0, 1, 2, ..., 10
}
```

### Match Expressions

```yen
match (value) {
    0 => print "zero";
    1 => print "one";
    2..10 => print "small number";
    10..=100 => print "medium number";
    _ => print "large number";
}

// With pattern guards
match (x) {
    n when n > 0 => print "positive";
    n when n < 0 => print "negative";
    _ => print "zero";
}
```

## Functions

### Function Declaration

```yen
func greet(name: string) {
    print "Hello, " + name;
}

func add(a: int, b: int) -> int {
    return a + b;
}
```

### Lambda Expressions

```yen
// Simple lambda
let square = |x| x * x;

// Multiple parameters
let add = |a, b| a + b;

// With closures
var multiplier = 10;
let multiply = |x| x * multiplier;
```

## Data Structures

### Structs

```yen
struct Point {
    x;
    y;
}

var p = Point { x: 10, y: 20 };
print p.x;
```

### Typed Structs with Methods

```yen
struct Vec2 {
    x: float;
    y: float;

    func len() -> float { return sqrt(this.x * this.x + this.y * this.y); }
    func scale(k: float) { this.x *= k; this.y *= k; }
}

impl Vec2 {
    func zero() -> Vec2 { return Vec2(0.0, 0.0); }   // called as Vec2.zero()
}

var v = Vec2(3.0, 4.0);        // positional constructor
let w = Vec2(x: 1.0, y: 2.0);  // named fields
v.scale(2.0);
print v;                       // Vec2(x: 6.0, y: 8.0)
```

Typed structs run in both the interpreter and the native compiler (`yenc`).
A `func init(...)` method, if present, acts as the constructor.

### Classes

Fields can be typed and have defaults: `let name: string;`, `let count = 0;`.

```yen
class Person {
    let name;
    let age;

    func greet() {
        print "Hello, I'm " + this.name;
    }

    func birthday() {
        this.age = this.age + 1;
    }
}

var person = Person {
    name: "Alice",
    age: 30
};

person.greet();
person.birthday();
```

### Enums

```yen
enum Color {
    Red,
    Green,
    Blue
}

match (color) {
    Color.Red => print "Red";
    Color.Green => print "Green";
    Color.Blue => print "Blue";
}
```

## Option and Result

```yen
func divide(a: int, b: int) -> Result<int, string> {
    if (b == 0) { return Err("division by zero"); }
    return Ok(a / b);
}

func half_of_quotient(a: int, b: int) -> Result<int, string> {
    let q = divide(a, b)?;      // returns the Err early
    return Ok(q / 2);
}

match (divide(10, 0)) {
    Ok(v) => print v;
    Err(e) => print "failed: ${e}";
}

let maybe: Option<int> = Some(3);
print maybe ?? 0;               // 3
print maybe.unwrap_or(0);       // 3
```

## Enums with Data

```yen
enum Shape {
    Circle(radius: float),
    Rect(w: float, h: float),
}

match (shape) {
    Shape.Circle(r) => print "circle ${r}";
    Shape.Rect(w, h) when w == h => print "square";
    Shape.Rect(w, h) => print "rect";
}
```

Enums can have methods, written in an `impl` block (`this` is the value):

```yen
enum Dir { North, East, South, West }
impl Dir {
    func turn_right() -> Dir {
        match (this) {
            Dir.North => return Dir.East;
            Dir.East => return Dir.South;
            Dir.South => return Dir.West;
            Dir.West => return Dir.North;
        }
    }
}
print Dir.North.turn_right() == Dir.East;   // true
```

## Traits and Trait Objects

A trait lists methods; structs implement it with `impl Trait for Type`. A
trait name used as a type (also written `dyn Trait`) holds any struct that
implements it, so different structs can live in one array:

```yen
trait Shape {
    func area() -> float;
    func name() -> string;
}
struct Circle { r: float; }
struct Square { side: float; }
impl Shape for Circle {
    func area() -> float { return 3.14159 * this.r * this.r; }
    func name() -> string { return "circle"; }
}
impl Shape for Square {
    func area() -> float { return this.side * this.side; }
    func name() -> string { return "square"; }
}

let shapes: [Shape] = [Circle(1.0), Square(2.0)];
for s in shapes { print s.name() + ": " + str(s.area()); }
let mixed = [Circle(2.0), Square(3.0)];   // inferred as [dyn Shape]
```

With `yenc`, a trait object is a reference-counted box and method calls
dispatch through a switch over the implementing structs (closed world).

## if let, while let and Labeled Loops

`if let` runs a block when a value matches a pattern, and `while let` loops
while it does (like Rust and Swift):

```yen
if let Some(port) = config.get("port") {
    print "port " + str(port);
} else {
    print "no port";
}

var stack = [1, 2, 3];
while let Some(top) = stack.try_pop() {   // try_pop: Some(last) or None
    print top;
}

if let Shape.Circle(r) = shape { print r; }
```

Loops can be named, and `break`/`continue` can target an outer loop (like Go
and Rust):

```yen
outer: for row in grid {
    for cell in row {
        if (cell < 0) { continue outer; }
        if (cell == 99) { break outer; }
    }
}
```

## Variadic Functions

The last parameter can collect any number of arguments into an array, and
`...xs` passes an array's elements as arguments:

```yen
func sum(...nums: int) -> int {
    var t = 0;
    for n in nums { t += n; }
    return t;
}
func log(level: string, ...parts: string) { print "[" + level + "] " + join(parts, " "); }

print sum(1, 2, 3);        // 6
print sum();               // 0
let xs = [10, 20, 30];
print sum(...xs);          // 60
print sum(1, ...xs, 4);    // 65
log("info", "server", "started");
```

## Function Values

`fn(param types) -> return type` is the type of any function value: a lambda
(with or without captures) or a named function. Function values can be stored
in variables, arrays, maps and struct fields, passed and returned:

```yen
class Emitter {
    let handlers: {string: [fn(string) -> void]};
    func on(event: string, handler: fn(string) -> void) {
        var list = this.handlers.get_or(event, []);
        list.push(handler);
        this.handlers[event] = list;
    }
    func emit(event: string, data: string) {
        for h in this.handlers.get_or(event, []) { h(data); }
    }
}

let ops: [fn(int, int) -> int] = [|a, b| a + b, |a, b| a * b];
struct Button { label: string; on_click: fn(string) -> string; }
func make_counter() -> fn() -> int {
    let c = atomic(0);
    return || c.inc();
}
```

With `yenc`, a function value is a reference-counted box holding the
captured values; calling it is one indirect call.

## Generics

Unannotated functions are already generic (specialized per call). Type
parameters name the types explicitly, and generic structs hold any type:

```yen
struct Stack<T> {
    items: [T];
    func push(item: T) { this.items.push(item); }
    func pop() -> Option<T> {
        if (len(this.items) == 0) { return None; }
        return Some(this.items.pop());
    }
}

struct Pair<A, B> { first: A; second: B; }

func largest<T>(xs: [T]) -> T {
    var best = xs[0];
    for x in xs { if (x > best) { best = x; } }
    return best;
}

let p = Pair(1, "one");              // Pair<int, string>, inferred
var s = Stack<int>([]);              // explicit type arguments
let names: Stack<string> = Stack([]); // or from the annotation
print largest([3, 9, 2]);            // 9
```

Type parameters can require traits (bounds); a call with a type that does
not implement them is a compile error at the call:

```yen
func describe<T: Shape + Named>(x: T) -> string {
    return x.name() + " with area " + str(x.area());
}
struct Holder<T: Shape> { item: T; }
```

Classes can be generic too, and take part in inheritance
(`class Scores extends Collection<int>`, `class Named<T> extends Collection<T>`):

```yen
class Repository<T: Identified> {
    let items: [T];
    func add(item: T) { this.items.push(item); }
    func find(id: int) -> Option<T> {
        for it in this.items { if (it.id() == id) { return Some(it); } }
        return None;
    }
}
let users: Repository<User> = Repository();
let b = Box(41);              // Box<int>, from init's parameter
```

Enums can be generic too:

```yen
enum Either<L, R> { Left(value: L), Right(value: R) }
enum Tree<T> { Leaf, Node(value: T, children: [Tree<T>]) }

func parse_num(s: string) -> Either<string, int> {
    if (str_is_numeric(s)) { return Either.Right(int(s)); }
    return Either.Left("not a number: " + s);
}

let t = Tree.Node(1, [Tree.Node(2, []), Tree.Node(3, [])]);   // Tree<int>
let leaf: Tree<int> = Tree.Leaf;                               // from the annotation
```

`yenc` compiles each instantiation (`Stack<int>`, `Stack<string>`,
`Tree<int>`) to its own native type, like C++ templates and Rust generics.

## CSV and terminal colors

```yen
let rows = csv_parse("name,city\nAna,\"Recife, PE\"\n");   // [[name, city], [Ana, Recife, PE]]
let people = csv_parse_header(text);                       // [{name: Ana, city: Recife, PE}]
csv_write("out.csv", rows);
print color_green("ok") + " " + color_bold(color_red("failed"));
print color_rgb(255, 128, 0, "orange");
```

String escapes: `\n \t \r \0 \\ \" \'`, `\xHH`, `\e` (ESC), and Unicode
`\u00e9` or `\u{1F680}` (written as UTF-8).

## Sets

```yen
var seen: Set<int> = set_new();
for x in [3, 1, 3, 2] { seen.add(x); }       // {3, 1, 2}: insertion order
print seen.has(2), seen.len();
for x in seen { print x; }

var a = set_from_list(["apple", "pear", "fig"]);
a = set_add(a, "kiwi");                        // the functional form works in both modes
print set_to_list(set_intersect(a, set_from_list(["fig", "kiwi"])));
```

Set functions: `set_new`, `set_from_list`, `set_add`, `set_remove`,
`set_contains`, `set_size`, `set_union`, `set_intersect`, `set_difference`,
`set_symmetric_diff`, `set_is_subset`, `set_to_list`. With `yenc`, `Set<T>` also
has methods (`add`, `has`, `remove`, `len`, `is_empty`, `to_list`, `union`,
`intersect`, `difference`) and works for any element type, structs included.

## JSON

`json_to_string` turns any value made of numbers, bools, strings, arrays,
maps, structs, tuples, `Option` and simple enums into JSON. `json_parse`
reads it back into a type and returns a `Result`:

```yen
struct Person { name: string; age: int; tags: [string]; nickname: Option<string>; }

let text = json_to_string(Person("Ana", 31, ["dev"], None));
// {"name":"Ana","age":31,"tags":["dev"],"nickname":null}

match (json_parse<Person>(text)) {
    Ok(p) => { print p.name; }
    Err(e) => { print "bad JSON: " + e; }
}
let r: Result<{string: [int]}, string> = json_parse("{\"a\": [1, 2]}");
```

With `yenc`, an encoder and a decoder are generated for each type (like
Rust's serde): missing fields keep their empty value and unknown fields are
skipped. In the interpreter, `json_parse(text)` returns `Ok(value)` with a
dynamic value.

## Files, OS, paths and time

```yen
io_write_file("notes.txt", "a\nb\n");
print io_read_lines("notes.txt");          // [a, b]
print fs_list_dir(".");                    // sorted names
print fs_exists("notes.txt"), fs_file_size("notes.txt");
fs_create_dir("out"); fs_copy("notes.txt", "out/n.txt"); fs_remove("out/n.txt");
print path_join("dir", "f.txt"), path_extension("a.tar.gz"), path_stem("/x/f.txt");
print os_exec("ls"), os_exec_status("make"), env_get("HOME"), os_args();
print str_pad_left("7", 3, "0"), str_reverse("abc"), str_count("banana", "an");
print time_now(), time_timestamp();
```

## Regular expressions and sockets

```yen
import 'regex';
import 'net.socket';

print regex_match("2024-12-18", "\\d{4}-\\d{2}-\\d{2}");   // true (whole string)
print regex_find_all("a1 b22", "\\d+");                    // [1, 22]
print regex_replace("hello", "l+", "L");                    // heLo
print regex_captures("id=42", "id=(\\d+)");                // [id=42, 42]

let server = socket_tcp();
socket_bind(server, "127.0.0.1", 8080);
socket_listen(server);
let conn = socket_accept(server);          // [client, "address:port"]
let client = conn[0];
print socket_recv(client);
socket_send(client, "hello\n");
socket_close(client);
```

HTTP server and client (`import 'net.http';`):

```yen
let srv = http_server(8080);
let req = http_server_next(srv);           // req.method, req.path, req.headers, req.body, req.client
http_server_respond(req.client, 200, {"Content-Type": "text/plain"}, "hi " + req.path);

let r = http_get("https://example.com/");   // r.status, r.body, r.headers (lowercase names)
let p = http_post(url, "{\"a\": 1}", "application/json");
```

Dates are float timestamps (seconds since the epoch, local time):

```yen
let t = datetime_parse("2024-06-07 13:45:30", "%Y-%m-%d %H:%M:%S");
print datetime_year(t), datetime_weekday(t);          // 2024 5 (0 = Sunday)
print datetime_format(datetime_add(t, 86400.0), "%d/%m/%Y");
print datetime_diff(datetime_now(), t) / 3600.0;      // hours since then
```

UDP: `socket_udp()`, `socket_send_to(fd, host, port, data)` and
`socket_recv_from(fd)`, which returns `[data, "address:port"]`.

Patterns use ECMAScript syntax in both modes. With `yenc`, `regex_search`
returns an `Option<string>` (the interpreter returns the text or null),
`socket_accept` returns the tuple `(int, string)`, and socket failures are
errors you can `catch`.

## Concurrency: goroutines and channels

```yen
import 'async';

func producer(ch: Chan<int>, n: int) {
    for i in 1..=n { send(ch, i * i); }
    close_chan(ch);
}

let ch = chan<int>(4);      // buffered channel of ints (capacity 4)
go producer(ch, 5);         // runs on its own thread
for v in ch {               // receives until the channel is closed
    print v;
}

let jobs: Chan<string> = chan(10);
jobs.send("a");             // method forms: send, recv, try_recv, close, len
print jobs.try_recv();      // Some(a); None when empty
go (|x| { print x; })(42);  // closures can be started too
go || jobs.send("b");       // or, without arguments: go || expr / go || { ... };
wait_all();                 // wait for every goroutine
```

`select` waits on several channels at once and runs the first arm that is
ready (arms are tried in order):

```yen
select {
    recv(jobs) as job => { handle(job); }
    send(results, last) => { print "delivered"; }
    timeout(100) => { print "nothing for 100 ms"; }   // or: default => { ... }
}
```

Shared state between goroutines uses an atomic counter or a mutex:

```yen
let hits = atomic(0);        // hits.inc(), .add(n), .get(), .set(v), .cas(old, new)
let lock = mutex();          // lock.lock(), .unlock(), .try_lock()
func work(hits: Atomic, lock: Mutex, log: [string]) {
    hits.inc();
    lock.lock();
    defer lock.unlock();
    log.push("done");
}
```

`chan(0)` is unbuffered: `send` waits for a receiver. With `yenc`, each
goroutine is a native thread; reference counts become atomic once the first
goroutine starts, and `YENC_SANITIZE=thread` builds with ThreadSanitizer.

## Tuples and Destructuring

A tuple groups a fixed number of values of different types:

```yen
func divmod(a: int, b: int) -> (int, int) {
    return (a / b, a % b);
}

let (q, r) = divmod(17, 5);        // destructuring
let person = ("Ana", 31);
print person.0;                    // Ana
let [x, y, z] = [10, 20, 30];      // arrays destructure too
let (_, rest) = divmod(9, 4);      // `_` skips a value

for (i, name) in enumerate(["a", "b"]) { print "${i}: ${name}"; }
for (k, v) in zip(keys, values) { print k + "=" + str(v); }
for (name, age) in ages { print name + " is " + str(age); }   // maps

struct Cfg { host: string; port: int; }
let {host, port} = Cfg("localhost", 8080);   // struct and class fields by name
```

Spread copies the elements of an array into an array literal:

```yen
let a = [1, 2, 3];
let b = [0, ...a, 4, ...a];        // [0, 1, 2, 3, 4, 1, 2, 3]
```

## Errors: throw, try, catch, finally

```yen
func parse_age(s: string) -> int {
    let n = int(s);                 // a bad string raises an error here
    if (n < 0) { throw "ValueError: negative age"; }
    return n;
}

try {
    print parse_age("-4");
} catch (ValueError | TypeError as e) {   // matches by name in the message
    print "bad input: " + e;
} finally {
    print "always runs";
}

try { risky(); } finally { cleanup(); }   // no catch: the error keeps going
```

With `yenc`, functions that cannot throw cost nothing, and error paths
release memory and run `finally`/`defer` blocks.

## Higher-Order Methods

```yen
let nums = [1, 2, 3, 4];
print nums.map(|x| x * 2).filter(|x| x > 2);   // [4, 6, 8]
print nums.reduce(0, |acc, x| acc + x);        // 10
print nums.find(|x| x > 2);                    // Some(3)
let ping = || "pong";                          // lambda without parameters
```

## Advanced Features

### Defer Statements

```yen
func process_file(path: string) {
    var file = open(path);
    defer close(file);  // Executed when scope exits
    
    // Process file...
    // file is automatically closed
}
```

### Assertions

```yen
assert(x > 0, "x must be positive");
assert(list_length(items) == 5);
```

### Range Expressions

```yen
var range = 0..10;        // Exclusive: [0, 1, ..., 9]
var inclusive = 0..=10;   // Inclusive: [0, 1, ..., 10]

for i in range {
    print i;
}
```

### Pattern Matching

```yen
// Literal patterns
match (x) {
    42 => print "the answer";
    _ => print "not the answer";
}

// Range patterns
match (score) {
    0..60 => print "F";
    60..70 => print "D";
    70..80 => print "C";
    80..90 => print "B";
    90..=100 => print "A";
    _ => print "Invalid score";
}

// Variable binding
match (value) {
    x => print "Got: " + x;
}

// Tuple patterns (future)
match (point) {
    (0, 0) => print "Origin";
    (x, 0) => print "On X axis";
    (0, y) => print "On Y axis";
    (x, y) => print "Point at " + x + "," + y;
}
```

## Modules and Imports

`import "geo/vec.yen" as geo;` keeps a module's names in their own namespace:

```yen
import "geo/vec.yen" as geo;
import "physics.yen" as phys;      // may also define Vec2 and length

let a = geo.Vec2(3.0, 4.0);
print geo.length(a);
let b: phys.Vec2 = phys.Vec2(1, 2);
print geo.Axis.Y;
```

With `yenc` each aliased module's functions, structs, enums, classes and
traits are separate, so two modules (or your program) can use the same names.
The interpreter loads every module into one namespace, so there the alias is
only a prefix and same-named declarations from different modules collide.
A plain `import "file.yen";` brings the declarations in without a prefix.

```yen
// Import module
import "path/to/module.yen";

// Export (future feature)
export func public_function() {
    // ...
}
```

## String Interpolation

```yen
var name = "Alice";
var age = 30;

// Future feature
// print "${name} is ${age} years old";

// Current workaround
print name + " is " + age + " years old";
```

## Best Practices

### Use `let` for Constants

```yen
let MAX_SIZE = 100;
let CONFIG_PATH = "/etc/config";
```

### Use Type Annotations for Clarity

```yen
func calculate_price(quantity: int, price: float) -> float {
    return quantity * price;
}
```

### Handle Errors with Assertions

```yen
func divide(a: int, b: int) -> int {
    assert(b != 0, "Division by zero");
    return a / b;
}
```

### Use Defer for Resource Cleanup

```yen
func process_data(path: string) {
    var resource = acquire_resource(path);
    defer release_resource(resource);
    
    // Process data
    // Resource is automatically released
}
```

### Prefer Pattern Matching over If-Else Chains

```yen
// Instead of:
if (x == 1) {
    // ...
} else if (x == 2) {
    // ...
} else {
    // ...
}

// Use:
match (x) {
    1 => { /* ... */ }
    2 => { /* ... */ }
    _ => { /* ... */ }
}
```
