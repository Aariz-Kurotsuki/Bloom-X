letx base: 100

func add_base(x: int) -> int: [ <~ x + base ]

func make_counter(start: int) -> func: [
    letx n: start
    func inc() -> int: [
        n = n + 1
        <~ n
    ]
    <~ inc
]

func make_adder(k: int) -> func: [
    func add(x: int) -> int: [ <~ x + k ]
    <~ add
]
