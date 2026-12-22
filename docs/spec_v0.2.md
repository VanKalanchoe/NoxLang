# NoxLang v0.2 Design Notes (Verse vs. C# vs. GDScript)

Before adding daily-driver v0.2 features, each feature was compared against **Verse**, **C#**, and **GDScript** to stay **Verse-first in safety and semantics** while keeping our clean curly-brace syntax.

| Feature | **Verse** | **C#** | **GDScript** | **NoxLang v0.2 Choice** |
| :--- | :--- | :--- | :--- | :--- |
| **String Interpolation** | `"Score: {Score}"` (direct `{expr}`) | `$"Score: {score}"` (`$` prefix) | `"Score: %d" % score` | **Pure Verse:** `"HP: {self.health}/{self.max_health}"` (`\{` escapes literal `{`) |
| **Maps / Dictionaries** | `[K]V`, `map{"a" => 1}`, **failable lookup** | `Dictionary<K, V>`, throws on missing key | `{"a": 1}`, silent `null` on missing key | **Verse + C#:** `Map<K, V>` or `[K]V`, `map { "a" => 1 }`, **failable `<decides>` `.get(k)`** (`if let v = m.get("a")`) + `m["a"] = 2`, `.has(k)`, `.remove(k)`, `.len()` |
| **Interfaces** | `interface` contracts, class implements | `interface` + `class C : I` | Duck typing (`has_method`) | **Verse + C#:** `interface Damageable { func take_damage(dmg: float) }` + `component Hero : Damageable` with compile-time conformance checking |
| **Math Stdlib** | `Sqrt`, `Sin`, `Cos`, `Clamp`, `Lerp`, `Pow`, `Floor`, `Ceil` | `MathF.*` | Global `sqrt`, `lerp`, `clamp`, ... | **Clean global built-ins** (zero boilerplate): `sqrt`, `sin`, `cos`, `tan`, `pow`, `floor`, `ceil`, `round`, `clamp`, `lerp` |

## Example v0.2 Code

```noxl
interface Damageable {
    func take_damage(amount: float)
    func get_health() -> float
}

component Hero : Damageable {
    @export var name: string = "Aria"
    @export var health: float = 100.0
    var inventory: Map<string, int> = map { "potion" => 3, "arrow" => 12 }

    func take_damage(amount: float) {
        self.health = clamp(self.health - amount, 0.0, 100.0)
    }

    func get_health() -> float {
        self.health
    }

    func use_item(item: string) <decides> -> int {
        let count = self.inventory.get(item)?
        (count > 0)?
        self.inventory[item] = count - 1
        count - 1
    }
}

func hit(target: Damageable, dmg: float) {
    target.take_damage(dmg)
    print("Remaining HP: {target.get_health()}")
}
```
