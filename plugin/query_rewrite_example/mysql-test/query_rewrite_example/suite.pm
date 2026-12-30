package My::Suite::Query_rewrite_example;

@ISA = qw(My::Suite);

return "No QUERY_REWRITE_EXAMPLE plugin"
  unless $ENV{QUERY_REWRITE_EXAMPLE_SO};

sub is_default { 1 }

bless { };
