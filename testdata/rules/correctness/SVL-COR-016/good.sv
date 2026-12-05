// Good: automatic local variable initialized directly or via std::randomize(...) with { ... }
class good_init_local;
  function int sum_pair(int a, int b);
    int acc = 0;
    acc = acc + a + b;
    return acc;
  endfunction

  task automatic rand_local();
    int unsigned x;
    int unsigned z;
    if (!std::randomize(x) with { x < 10; }) $fatal;
    z = x + 1;
    $display("%0d", z);
  endtask
endclass
