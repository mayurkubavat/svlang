// IEEE 1800-2023 §19.6.1.2:
// functions inside cross blocks (CrossQueueType / CrossValType),
// function-call & ternary cross bin selects, binsof/intersect/with.
module coverage_cross_functions;
  bit [1:0] a, b;
  bit       sel;

  covergroup cg;
    cp_a: coverpoint a {
      bins vals[] = {[0:3]};
    }
    cp_b: coverpoint b {
      bins vals[] = {[0:3]};
    }

    cx_ab: cross cp_a, cp_b {
      function CrossQueueType make_diag(int offset);
        CrossQueueType q;
        CrossValType   v;
        for (int i = 0; i < 4; i++) begin
          v = '{i, (i + offset) & 3};
          q.push_back(v);
        end
        return q;
      endfunction

      bins diag0  = make_diag(0);
      bins choose = sel ? make_diag(0) : make_diag(1);
      bins hi_hit = binsof(cp_a) intersect {2, 3} && binsof(cp_b) intersect {2, 3};
      bins filtered = binsof(cp_a) with (cp_a > cp_b);
    }
  endgroup

  cg cov_inst;
  initial begin
    cov_inst = new();
    a = 2'd1;
    b = 2'd2;
    sel = 1'b1;
    cov_inst.sample();
  end
endmodule
